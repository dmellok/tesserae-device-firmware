#include "provisioning.h"
#include "panel/busy_sleep.h"
#include "app_config.h"
#include "ble_setup.h"   /* -> TESSERAE_BLE_SETUP_AVAILABLE */
#include "buttons.h"
#include "relay.h"       /* RELAY_DEFAULT_URL */
#include "rest_config.h"
#include "wifi_manager.h"
#include "memory_diag.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mdns.h"

static const char *TAG = "portal";

#define BIT_CREDS_SAVED  BIT0
#define BIT_BLE_REQUESTED BIT1
static EventGroupHandle_t s_done;
static TaskHandle_t s_dns_task = NULL;
/* Owned by dns_hijack_task, but closed by the teardown below: deleting a
 * task runs no cleanup, so without this the UDP socket stays bound to :53
 * and the next portal's bind() fails -- no DNS hijack, no auto-popup. */
static int s_dns_sock = -1;
static TaskHandle_t s_button_task = NULL;
static httpd_handle_t s_httpd = NULL;
static esp_netif_t *s_ap_netif = NULL;
static bool s_mdns_up = false;

/* Idle tracker for PROVISION_PORTAL_TIMEOUT_S. Each STA-connect bumps the
 * counter and pushes the deadline out; when the last STA leaves we reset
 * the deadline to now + PROVISION_PORTAL_TIMEOUT_S. A user actively in the
 * captive portal therefore never gets timed out -- only an abandoned AP
 * with no phone joined eventually trips. */
static int        s_ap_clients = 0;
static int64_t    s_idle_deadline_us = 0;
static esp_event_handler_instance_t s_ap_evt_handle = NULL;

/* Pre-scan cache: filled once at portal start (in STA mode, before the AP
 * comes up) and rendered into the form's <select> so the user can click a
 * nearby SSID instead of typing. Bounded; scans rarely turn up more than a
 * handful of unique networks in a residential context. */
#define SCAN_MAX 12
typedef struct {
    char    ssid[33];
    int8_t  rssi;
    bool    secure;
} scan_entry_t;
static scan_entry_t s_scan[SCAN_MAX];
static int          s_scan_count = 0;

#ifdef TESSERAE_BLE_SETUP_AVAILABLE
/* Runs from provisioning_begin(), before the slow e-paper portal splash is
 * painted. That makes the physical switch responsive as soon as the AP/web
 * page is live instead of missing a hold that begins and ends during refresh. */
static void ble_switch_button_task(void *arg)
{
    (void)arg;
    int held_ms = 0;
    while (1) {
        if (buttons_maintenance_is_pressed()) {
            held_ms += 50;
            if (held_ms >= BLE_MAINTENANCE_HOLD_S * 1000) {
                /* Formatted logging (including the capture hook) can overflow
                 * this 2 KB task. Let the main-task consumer log the request. */
                xEventGroupSetBits(s_done, BIT_BLE_REQUESTED);
                while (1) vTaskDelay(pdMS_TO_TICKS(1000));
            }
        } else {
            held_ms = 0;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}
#endif

/* ---------- minimal wildcard DNS hijack ----------
 *
 * Listens on UDP/53 and answers every A query with our AP IP (192.168.4.1).
 * Phones probe known URLs (captive.apple.com, connectivitycheck.gstatic.com,
 * etc.); routing those to us makes the OS pop up our HTTP form automatically.
 *
 * We don't parse the DNS query body -- we just copy the question section
 * back, set QR=1 / AA=1 / RCODE=0, and append one A-record answer.        */

static void dns_hijack_task(void *arg)
{
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { ESP_LOGE(TAG, "dns sock fail"); vTaskDelete(NULL); }

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_ANY),
        .sin_port = htons(53),
    };
    if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "dns bind fail");
        close(sock); vTaskDelete(NULL);
    }
    s_dns_sock = sock;

    /* 192.168.4.1 in network byte order */
    const uint8_t our_ip[4] = {192, 168, 4, 1};

    uint8_t buf[512];
    while (1) {
        struct sockaddr_in src;
        socklen_t slen = sizeof(src);
        int n = recvfrom(sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&src, &slen);
        if (n < 12) continue;   /* DNS header is 12 bytes minimum */

        /* Flip QR (response), AA (authoritative), set ANCOUNT=1 */
        buf[2] = 0x84;   /* QR=1 AA=1 OPCODE=0 */
        buf[3] = 0x00;   /* RCODE=0 */
        buf[6] = 0x00; buf[7] = 0x01;   /* ANCOUNT */
        buf[8] = 0x00; buf[9] = 0x00;   /* NSCOUNT */
        buf[10]= 0x00; buf[11]= 0x00;   /* ARCOUNT */

        /* Append answer: pointer to qname (0xC00C), TYPE A, CLASS IN,
         * TTL=60, RDLENGTH=4, RDATA=192.168.4.1 */
        int p = n;
        buf[p++] = 0xC0; buf[p++] = 0x0C;
        buf[p++] = 0x00; buf[p++] = 0x01;   /* TYPE A */
        buf[p++] = 0x00; buf[p++] = 0x01;   /* CLASS IN */
        buf[p++] = 0x00; buf[p++] = 0x00;   /* TTL hi */
        buf[p++] = 0x00; buf[p++] = 0x3C;   /* TTL = 60s */
        buf[p++] = 0x00; buf[p++] = 0x04;   /* RDLENGTH */
        for (int i = 0; i < 4; i++) buf[p++] = our_ip[i];

        sendto(sock, buf, p, 0, (struct sockaddr *)&src, slen);
    }
}

/* ---------- HTML ----------
 *
 * Inline CSS uses Tesserae's "Paper" design tokens (tesserae.ink: paper
 * #eeeae1, sheets #fffdf8, ink #1c1b19, red ink #b8352a, 2 px corners). We can't reach out to fetch CSS files in the
 * captive portal so everything ships inline -- ~3 KB total page weight,
 * chunked-sent to keep stack usage modest.
 */
static const char k_head[] =
"<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\">"
"<title>Tesserae Setup</title>"
"<style>"
":root{--paper:#eeeae1;--sheet:#fffdf8;--ink:#1c1b19;--ink-2:#55524b;--ink-3:#7a766c;"
"--red:#b8352a;--red-hover:#9e2c22;--red-soft:#f3dcd6;--hairline:#e0dacd;"
"--hairline-strong:#cfc8b8;--sunk:#f1ece1;--focus:#2b4e9b;--radius:2px;"
"--ui:'Archivo','Helvetica Neue',Arial,sans-serif;"
"--mono:'Martian Mono',ui-monospace,SFMono-Regular,Menlo,monospace}"
"*{box-sizing:border-box}"
/* Lock the page to the viewport: no horizontal pan/overscroll (keeps pinch-zoom). */
"html,body{overflow-x:hidden;overscroll-behavior-x:none;max-width:100%;width:100%}"
"body{margin:0;padding:28px 16px env(safe-area-inset-bottom);font-family:var(--ui);"
"font-size:15px;background:var(--paper);color:var(--ink);line-height:1.45;"
"-webkit-text-size-adjust:100%;-webkit-font-smoothing:antialiased}"
"main{max-width:480px;margin:0 auto}"
".brand{display:flex;align-items:center;gap:10px;margin:0 0 4px;"
"font-weight:700;font-size:21px;letter-spacing:-0.01em}"
".brand-mark{width:32px;height:32px;flex:none}"
".tag{font-family:var(--mono);font-size:11px;letter-spacing:0.08em;"
"text-transform:uppercase;color:var(--red);margin:0 0 20px}"
".ver{text-align:center;color:var(--ink-3);font-size:11px;margin:20px 0 0;font-family:var(--mono)}"
".card{background:var(--sheet);border:1px solid var(--hairline);"
"border-radius:var(--radius);padding:18px 16px;margin-bottom:14px}"
".card h2{margin:0 0 14px;font-family:var(--mono);font-size:11px;font-weight:400;"
"text-transform:uppercase;letter-spacing:0.08em;color:var(--red)}"
".status{display:grid;grid-template-columns:auto 1fr;gap:6px 12px;"
"font-size:13px;color:var(--ink-2);margin-bottom:14px;padding:14px 16px;"
"background:var(--sheet);border:1px solid var(--hairline);border-radius:var(--radius)}"
".status .k{font-weight:600;color:var(--ink)}"
".status code{font-family:var(--mono);font-size:12px;background:var(--sunk);"
"padding:1px 6px;border-radius:var(--radius)}"
".ble-switch{display:flex;gap:11px;align-items:flex-start;margin:0 0 14px;"
"padding:12px 14px;border:1px solid var(--hairline-strong);border-radius:var(--radius);"
"background:var(--sunk);color:var(--ink-2);font-size:13px}"
".ble-switch svg{width:18px;height:18px;flex:none;margin-top:1px;color:var(--red)}"
".ble-switch strong{color:var(--ink)}"
".field{margin-bottom:14px}"
".field:last-child{margin-bottom:0}"
"label{display:block;font-weight:600;font-size:13px;margin-bottom:6px;color:var(--ink)}"
"input,select{width:100%;height:40px;padding:0 12px;border:1px solid var(--hairline-strong);"
"border-radius:var(--radius);background:var(--sheet);font:inherit;font-size:15px;"
"color:var(--ink);-webkit-appearance:none;appearance:none}"
"input:focus,select:focus{outline:2px solid var(--focus);outline-offset:1px;border-color:var(--ink)}"
"select{background-image:linear-gradient(45deg,transparent 50%,var(--ink-3) 50%),"
"linear-gradient(135deg,var(--ink-3) 50%,transparent 50%);"
"background-position:calc(100% - 16px) 50%,calc(100% - 11px) 50%;"
"background-size:5px 5px,5px 5px;background-repeat:no-repeat;padding-right:28px;cursor:pointer}"
".pw{position:relative}"
".pw input{padding-right:64px}"
".pw button{position:absolute;right:4px;top:29px;height:32px;"
"background:none;border:0;color:var(--red);font:inherit;font-size:13px;"
"font-weight:600;padding:0 10px;cursor:pointer;border-radius:var(--radius)}"
".pw button:hover{background:var(--sunk)}"
".hint{margin-top:6px;font-size:12px;color:var(--ink-3)}"
".hint code{font-family:var(--mono);background:var(--sunk);padding:1px 5px;"
"border-radius:var(--radius);font-size:11px}"
".err{background:var(--red-soft);border:1px solid var(--red);color:var(--red-hover);"
"padding:12px 14px;border-radius:var(--radius);margin-bottom:14px;font-size:14px}"
"/* Local / Cloud / Relay: a segmented control of radios. Works with no JS"
"   at all (the radios still post `mode`); JS only adds the show/hide. The"
"   track is a sunk paper strip and the selected segment lifts out of it as"
"   an ink-edged sheet. .modes is position:relative because the radios are"
"   absolutely positioned and would otherwise escape to the nearest"
"   positioned ancestor. */"
".modes{position:relative;display:flex;gap:4px;margin:0 0 14px;padding:4px;"
"background:var(--sunk);border:1px solid var(--hairline);border-radius:var(--radius)}"
".modes input{position:absolute;opacity:0;pointer-events:none}"
".modes label{flex:1;display:flex;align-items:center;justify-content:center;"
"gap:7px;margin:0;padding:9px 8px;font-size:14px;font-weight:600;"
"color:var(--ink-2);border:1px solid transparent;border-radius:var(--radius);cursor:pointer;"
"user-select:none;-webkit-user-select:none}"
".modes label svg{width:14px;height:14px;flex:none;opacity:.6}"
".modes input:checked+label{background:var(--sheet);color:var(--ink);border-color:var(--hairline-strong)}"
".modes input:checked+label svg{opacity:1;color:var(--red)}"
".modes input:focus-visible+label{outline:2px solid var(--focus);outline-offset:1px}"
"button.submit{width:100%;height:44px;border:0;border-radius:var(--radius);"
"background:var(--red);color:var(--sheet);font:inherit;font-size:15px;"
"font-weight:600;cursor:pointer;margin-top:4px}"
"button.submit:hover{background:var(--red-hover)}"
"button.submit:active{transform:translateY(1px)}"
"</style></head><body><main>"
/* Brand mark: the current Tesserae server logo (tesserae.ink Logo.astro):
 * ink tile, red square top right, paper square bottom left. */
"<div class=\"brand\">"
"<svg class=\"brand-mark\" viewBox=\"0 0 256 256\" width=\"32\" height=\"32\" aria-hidden=\"true\">"
"<rect width=\"256\" height=\"256\" rx=\"72\" fill=\"#1C1B19\"/>"
"<path d=\"M128 55H174A27 27 0 0 1 201 82V128H128Z\" fill=\"#D0493C\"/>"
"<path d=\"M55 128H128V201H82A27 27 0 0 1 55 174Z\" fill=\"#FFFDF8\"/>"
"</svg>"
"<span>Tesserae</span></div>"
"<p class=\"tag\">Device setup</p>";

/* WiFi card; %s x2 = (ssid prefill, scan-picker HTML or empty) */
static const char k_form_wifi_fmt[] =
"<form method=\"POST\" action=\"/save\">"
"<section class=\"card\"><h2>WiFi network</h2>"
"<div class=\"field\">"
"<label for=\"ssid\">Network name (SSID) *</label>"
"<input id=\"ssid\" name=\"ssid\" required maxlength=\"32\" "
"autocomplete=\"off\" value=\"%s\" placeholder=\"my-home-wifi\">"
"</div>"
"%s"
"<div class=\"field pw\">"
"<label for=\"wifi-pw\">Password</label>"
"<input id=\"wifi-pw\" name=\"pass\" type=\"password\" maxlength=\"64\" autocomplete=\"off\">"
"<button type=\"button\" data-toggle=\"wifi-pw\" aria-label=\"Show password\">Show</button>"
"<p class=\"hint\">Leave blank to keep the current password.</p>"
"</div>"
"</section>";

/* Local, Cloud or Relay switch, in chunks so the `checked` attributes can be
 * spliced in without a stack buffer (the markup outgrew one, and render_form
 * is already tight on stack -- see the task-stack note below).
 *
 * The glyphs are filled rather than stroked because they render at 14 px, where
 * a 2 px stroke turns to mush. Local is the four-tile mosaic from the brand
 * mark ("these tiles, right here"), Cloud is a cloud, and Relay is a pair of
 * arrows passing each other: a panel that reaches its server through
 * something in the middle. */
static const char k_form_modes_a[] =
"<div class=\"modes\" role=\"radiogroup\" aria-label=\"Connection\">"
"<input type=\"radio\" id=\"mode-local\" name=\"mode\" value=\"local\"";

static const char k_form_modes_b[] =
">"
"<label for=\"mode-local\">"
"<svg viewBox=\"0 0 16 16\" fill=\"currentColor\" aria-hidden=\"true\">"
"<rect x=\"1\" y=\"1\" width=\"6\" height=\"6\" rx=\"1.4\"/>"
"<rect x=\"9\" y=\"1\" width=\"6\" height=\"6\" rx=\"1.4\"/>"
"<rect x=\"1\" y=\"9\" width=\"6\" height=\"6\" rx=\"1.4\"/>"
"<rect x=\"9\" y=\"9\" width=\"6\" height=\"6\" rx=\"1.4\"/>"
"</svg>Local</label>"
"<input type=\"radio\" id=\"mode-cloud\" name=\"mode\" value=\"cloud\"";

static const char k_form_modes_c[] =
">"
"<label for=\"mode-cloud\">"
"<svg viewBox=\"0 0 24 24\" fill=\"currentColor\" aria-hidden=\"true\">"
"<path d=\"M6.8 19.5h10.7a4.6 4.6 0 0 0 .5-9.17A6.6 6.6 0 0 0 6 8.2a5.65 5.65 0 0 0 .8 11.3Z\"/>"
"</svg>Cloud</label>"
"<input type=\"radio\" id=\"mode-relay\" name=\"mode\" value=\"relay\"";

static const char k_form_modes_d[] =
">"
"<label for=\"mode-relay\">"
"<svg viewBox=\"0 0 16 16\" fill=\"currentColor\" aria-hidden=\"true\">"
"<path d=\"M2 4.5h7.2V2l4.3 3.5-4.3 3.5V6.5H2zM14 11.5H6.8V14l-4.3-3.5L6.8 7v2.5H14z\"/>"
"</svg>Relay</label>"
"</div>";

/* Tesserae server card; %s x1 = (server_url) */
static const char k_form_server_fmt[] =
"<section class=\"card\" id=\"card-local\"><h2>Tesserae server</h2>"
"<div class=\"field\">"
"<label for=\"server_url\">Server URL *</label>"
"<input id=\"server_url\" name=\"server_url\" maxlength=\"159\" "
"inputmode=\"url\" autocapitalize=\"none\" autocorrect=\"off\" spellcheck=\"false\" "
"autocomplete=\"off\" value=\"%s\" placeholder=\"http://tesserae.local:8765\">"
"<p class=\"hint\">Base URL of your Tesserae server. The device registers over "
"REST; approve it in <code>Settings &rarr; Devices</code>.</p>"
"</div>"
"<div class=\"field\">"
"<label for=\"pairing_code\">Pairing code <span style=\"color:var(--muted);font-weight:400\">(optional)</span></label>"
"<input id=\"pairing_code\" name=\"pairing_code\" maxlength=\"15\" autocomplete=\"off\">"
"<p class=\"hint\">Leave blank for zero-touch (approve in the UI). Set a code "
"only if your server requires admin-gated pairing.</p>"
"</div>"
"</section>";

/* Cloud-relay card; %s x2 = (relay_url, relay status line).
 * A remote panel never reaches the home instance, so it fills THIS card
 * instead of the server one: relay URL + the pairing code shown by
 * Settings -> Cloud relay -> Add a remote panel. */
static const char k_form_relay_fmt[] =
"<section class=\"card\" id=\"card-relay\"><h2>Remote panel (cloud relay)</h2>"
"<p class=\"hint\">For a panel that is NOT on the same network as your "
"Tesserae server. It reaches the dashboard through an encrypted relay "
"mailbox and never needs the server's address.</p>"
"<div class=\"field\">"
"<label for=\"relay_url\">Relay URL</label>"
"<input id=\"relay_url\" name=\"relay_url\" maxlength=\"159\" "
"inputmode=\"url\" autocapitalize=\"none\" autocorrect=\"off\" spellcheck=\"false\" "
"autocomplete=\"off\" value=\"%s\" placeholder=\"" RELAY_DEFAULT_URL "\">"
"</div>"
"<div class=\"field\">"
"<label for=\"relay_code\">Pairing code</label>"
"<input id=\"relay_code\" name=\"relay_code\" maxlength=\"23\" "
"autocapitalize=\"characters\" autocomplete=\"off\">"
"<p class=\"hint\">From <code>Settings &rarr; Cloud relay &rarr; Add a remote "
"panel</code>. Codes are single-use and expire in about 10 minutes. %s</p>"
"</div>"
"</section>";

/* Tesserae Cloud card; %s x1 = (status line). The address is fixed, so the
 * only thing to type is the claim code the console shows. */
static const char k_form_cloud_fmt[] =
"<section class=\"card\" id=\"card-cloud\"><h2>Tesserae Cloud</h2>"
"<p class=\"hint\">Pairs this panel with your account at "
"<code>" SETUP_CLOUD_URL "</code>. Nothing to host.</p>"
"<div class=\"field\">"
"<label for=\"cloud_code\">Claim code *</label>"
"<input id=\"cloud_code\" name=\"cloud_code\" maxlength=\"15\" inputmode=\"numeric\" "
"autocomplete=\"off\" placeholder=\"1234 5678\">"
"<p class=\"hint\">Eight digits from <code>Settings &rarr; Panels &rarr; Add a "
"panel</code> in Tesserae Cloud. Good for an hour; one panel per code. %s</p>"
"</div>"
"</section>";

static const char k_form_end[] =
"<button class=\"submit\" type=\"submit\">Save &amp; restart</button>"
"</form>";

/* JS at end: password show/hide + scan-picker click-to-fill. Inline, no
 * dependencies; runs after the DOM is parsed since it's at the bottom. */
static const char k_tail[] =
"<script>"
"document.querySelectorAll('[data-toggle]').forEach(b=>{"
"b.addEventListener('click',()=>{"
"const i=document.getElementById(b.dataset.toggle);"
"const s=i.type==='password';"
"i.type=s?'text':'password';"
"b.textContent=s?'Hide':'Show';"
"});"
"});"
"const pick=document.getElementById('ssid-pick');"
"if(pick){const si=document.getElementById('ssid-idx');"
"pick.addEventListener('change',e=>{"
"const o=e.target.selectedOptions[0];if(si)si.value=o&&o.dataset.i||'';"
"if(e.target.value){document.getElementById('ssid').value=e.target.value;"
"document.getElementById('wifi-pw').focus();}"
"});"
"document.getElementById('ssid').addEventListener('input',()=>{if(si)si.value='';});}"
/* Local, Cloud or Relay: show one card, and move the `required` attribute onto
   the field that mode actually needs. Without this the browser refused to submit a
   relay-only setup because the server URL was permanently required. */
"function tessMode(){"
"var on=document.querySelector('.modes input:checked');var m=on?on.value:'local';"
"['local','cloud','relay'].forEach(function(k){var c=document.getElementById('card-'+k);"
"if(c)c.style.display=m===k?'':'none';});"
"var s=document.getElementById('server_url'),c=document.getElementById('relay_code'),"
"k=document.getElementById('cloud_code');"
"if(s){s.required=m==='local';}"
"if(c){c.required=m==='relay';}"
"if(k){k.required=m==='cloud';}"
"}"
"document.querySelectorAll('.modes input').forEach(function(r){"
"r.addEventListener('change',tessMode);});"
"tessMode();"
/* Prepend http:// on submit when the scheme is omitted (server also enforces). */
"var f=document.querySelector('form');"
"if(f){f.addEventListener('submit',function(){"
"var s=document.getElementById('server_url');"
"if(s){var v=s.value.trim();"
"if(v&&!/^https?:\\/\\//i.test(v)){v='http://'+v;}s.value=v;}"
"});}"
"</script>"
"<footer class=\"ver\">Tesserae firmware v" FW_VERSION "</footer>"
"</main></body></html>";

static const char k_thanks_html[] =
"<!doctype html><html><head><meta charset=\"utf-8\">"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
"<title>Saved</title>"
"<style>"
"body{margin:0;padding:40px 16px;background:#eeeae1;color:#1c1b19;"
"font-family:'Archivo','Helvetica Neue',Arial,sans-serif;text-align:center}"
".card{max-width:380px;margin:0 auto;background:#fffdf8;border:1px solid #e0dacd;"
"border-radius:2px;padding:28px 20px}"
"h1{margin:0 0 8px;font-size:20px;color:#b8352a}"
"p{margin:0;color:#7a766c;font-size:14px;line-height:1.5}"
"</style></head><body>"
"<div class=\"card\"><h1>Saved</h1>"
"<p>Tesserae will reboot and apply the new settings now.</p></div>"
"</body></html>";

/* Escape &, <, >, " for safe interpolation into HTML attribute values. */
static void html_escape(const char *src, char *dst, size_t dst_sz)
{
    size_t o = 0;
    for (const char *p = src; *p; p++) {
        const char *rep;
        switch (*p) {
            case '&': rep = "&amp;";  break;
            case '<': rep = "&lt;";   break;
            case '>': rep = "&gt;";   break;
            case '"': rep = "&quot;"; break;
            default:
                if (o + 1 >= dst_sz) { dst[o] = '\0'; return; }
                dst[o++] = *p;
                continue;
        }
        size_t rl = strlen(rep);
        if (o + rl >= dst_sz) break;
        memcpy(dst + o, rep, rl);
        o += rl;
    }
    dst[o] = '\0';
}

/* Pull a named field out of x-www-form-urlencoded body into dst, decoding
 * %xx and '+' as it copies. The bound applies to the decoded bytes: a
 * Chinese SSID is 3 bytes per character but 9 percent-encoded, so cutting
 * the raw value to dst_sz first lost everything past the third character. */
static bool form_field(const char *body, const char *key, char *dst, size_t dst_sz)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            const char *v = p + klen + 1;
            size_t o = 0;
            for (; *v && *v != '&' && o + 1 < dst_sz; v++) {
                if (*v == '+') dst[o++] = ' ';
                else if (*v == '%' && isxdigit((unsigned char)v[1]) && isxdigit((unsigned char)v[2])) {
                    char hex[3] = { v[1], v[2], 0 };
                    dst[o++] = (char)strtol(hex, NULL, 16);
                    v += 2;
                } else dst[o++] = *v;
            }
            dst[o] = '\0';
            return true;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    return false;
}

/* ---------- HTTP handlers ---------- */

/* Send one chunk, treating "" as nothing to send.
 *
 * NOT a micro-optimisation -- it is a correctness guard. A zero-length chunk is
 * how HTTP chunked encoding signals END OF RESPONSE ("0\r\n\r\n"), and
 * httpd_resp_send_chunk() emits exactly that for buf_len == 0. So
 * httpd_resp_sendstr_chunk(req, "") silently TRUNCATES the page at that point:
 * everything after it is written to a connection the browser has already
 * stopped reading. That is how the Local/Remote switch shipped with its Remote
 * half, both server cards and the Save button missing -- the conditional
 * `checked` splice passed "" for the segment that was not selected.
 *
 * Any optional/conditional fragment must go through this, never the raw call. */
static void send_chunk(httpd_req_t *req, const char *s)
{
    if (s && s[0]) httpd_resp_sendstr_chunk(req, s);
}

/* Render the settings form with live NVS values pre-filled and an optional
 * error banner. Sent chunked so we don't need a multi-KB stack buffer. */
static esp_err_t render_form(httpd_req_t *req, const char *error)
{
    const rest_config_t *cfg = rest_config_get();

    char ssid[33] = {0};
    wifi_creds_get_ssid(ssid, sizeof ssid);
    char ip[16] = {0};
    bool have_ip = wifi_manager_get_sta_ip(ip, sizeof ip);

    char e_ssid[160], e_server[640], e_devid[160];
    html_escape(ssid,                    e_ssid,   sizeof e_ssid);
    html_escape(cfg->server_url,         e_server, sizeof e_server);
    html_escape(rest_config_device_id(), e_devid,  sizeof e_devid);

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* Never cache the setup page. It is regenerated per request -- current
     * config, fresh scan results, live status -- so a cached copy is always
     * stale, and after a firmware update the browser will happily keep
     * showing the OLD form until the user finds a hard refresh. Captive
     * portals get cached aggressively, so say so explicitly. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_sendstr_chunk(req, k_head);

    if (error && *error) {
        httpd_resp_sendstr_chunk(req, "<div class=\"err\">");
        httpd_resp_sendstr_chunk(req, error);   /* our own constant strings, safe */
        httpd_resp_sendstr_chunk(req, "</div>");
    }

    /* Status strip: device id + broker + STA IP (or "setup AP" when the
     * captive portal is up and the device has no STA association yet). */
    char status[512];
    snprintf(status, sizeof status,
        "<div class=\"status\">"
        "<span class=\"k\">Device id</span><span><code>%s</code></span>"
        "<span class=\"k\">Server</span><span><code>%s</code></span>"
        "<span class=\"k\">IP</span><span><code>%s</code></span>"
        "</div>",
        e_devid, e_server[0] ? e_server : "(not set)", have_ip ? ip : "(setup AP)");
    httpd_resp_sendstr_chunk(req, status);

#ifdef TESSERAE_BLE_SETUP_AVAILABLE
    char ble_switch[320];
    snprintf(ble_switch, sizeof ble_switch,
        "<div class=\"ble-switch\">"
        "<svg viewBox=\"0 0 24 24\" fill=\"none\" stroke=\"currentColor\" "
        "stroke-width=\"2\" aria-hidden=\"true\"><path d=\"M7 7l10 10-5 5V2l5 5L7 17\"/>"
        "</svg><span><strong>Prefer the Tesserae app?</strong> Hold %s for %d "
        "seconds to switch to Bluetooth setup.</span></div>",
        BOARD_BTN_REFRESH_LABEL, BLE_MAINTENANCE_HOLD_S);
    httpd_resp_sendstr_chunk(req, ble_switch);
#endif

    /* Build the scan-picker <select> block from the cached scan results.
     * Empty string if the scan turned up nothing -- the form still renders
     * with the bare SSID input. */
    char picker[1024] = "";
    if (s_scan_count > 0) {
        size_t o = (size_t)snprintf(picker, sizeof picker,
            "<div class=\"field\">"
            "<label for=\"ssid-pick\">Or pick a nearby network</label>"
            "<select id=\"ssid-pick\" autocomplete=\"off\">"
            "<option value=\"\">-- pick a network --</option>");
        for (int i = 0; i < s_scan_count && o + 128 < sizeof picker; i++) {
            char esc[96];
            html_escape(s_scan[i].ssid, esc, sizeof esc);
            int n = snprintf(picker + o, sizeof picker - o,
                "<option value=\"%s\" data-i=\"%d\">%s (%d dBm%s)</option>",
                esc, i, esc, s_scan[i].rssi, s_scan[i].secure ? "" : ", open");
            if (n < 0 || (size_t)n >= sizeof picker - o) break;
            o += (size_t)n;
        }
        /* ssid_idx carries the picked entry so /save joins the network by
         * its raw scanned bytes. A router broadcasting its name in GBK
         * shows as mangled text that the browser can't post back intact. */
        if (o + 80 < sizeof picker) {
            snprintf(picker + o, sizeof picker - o,
                "</select><input type=\"hidden\" id=\"ssid-idx\" name=\"ssid_idx\"></div>");
        }
    }

    /* form_wifi must hold: ~580 bytes of literal HTML + escaped ssid + picker
     * (up to ~1 KB). 2048 leaves headroom. form_server holds literal + the
     * escaped server URL; 1400 covers worst case. */
    char form_wifi[2048];
    snprintf(form_wifi, sizeof form_wifi, k_form_wifi_fmt, e_ssid, picker);
    httpd_resp_sendstr_chunk(req, form_wifi);

    char form_server[1400];
    bool cloud_mode = strcmp(cfg->server_url, SETUP_CLOUD_URL) == 0;
    {
        /* Preselect the mode this device is actually in, so the form opens on
         * the card the operator is most likely to want. Local is the default. */
        bool relay_mode = rest_config_relay_ready() || cfg->relay_code[0];
        httpd_resp_sendstr_chunk(req, k_form_modes_a);
        send_chunk(req, (relay_mode || cloud_mode) ? "" : " checked");
        httpd_resp_sendstr_chunk(req, k_form_modes_b);
        send_chunk(req, (cloud_mode && !relay_mode) ? " checked" : "");
        httpd_resp_sendstr_chunk(req, k_form_modes_c);
        send_chunk(req, relay_mode ? " checked" : "");
        httpd_resp_sendstr_chunk(req, k_form_modes_d);
    }

    /* The local card shows the server typed for a local server; the cloud
     * address lives on its own card and would only confuse here. */
    snprintf(form_server, sizeof form_server, k_form_server_fmt, cloud_mode ? "" : e_server);
    httpd_resp_sendstr_chunk(req, form_server);

    snprintf(form_server, sizeof form_server, k_form_cloud_fmt,
             (cloud_mode && cfg->device_token[0]) ? "This panel is already paired with the "
                                                     "cloud; a new code re-pairs it."
                                                   : "");
    httpd_resp_sendstr_chunk(req, form_server);

    {
        /* Reuse form_server's buffer: the two cards are rendered one after the
         * other and render_form is already tight on stack (see the task-stack
         * note below). */
        char e_relay[640];
        html_escape(cfg->relay_url[0] ? cfg->relay_url : RELAY_DEFAULT_URL,
                    e_relay, sizeof e_relay);
        snprintf(form_server, sizeof form_server, k_form_relay_fmt, e_relay,
                 rest_config_relay_ready() ? "This panel is already paired; "
                                             "entering a new code re-pairs it."
                                           : "");
        httpd_resp_sendstr_chunk(req, form_server);
    }

    httpd_resp_sendstr_chunk(req, k_form_end);
    httpd_resp_sendstr_chunk(req, k_tail);
    httpd_resp_sendstr_chunk(req, NULL);   /* terminate chunked response */
    return ESP_OK;
}

static esp_err_t h_root(httpd_req_t *req)
{
    return render_form(req, NULL);
}

static esp_err_t h_save(httpd_req_t *req)
{
    char body[1024];
    int total = 0;
    while (total < (int)sizeof(body) - 1) {
        int n = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (n <= 0) break;
        total += n;
    }
    body[total] = '\0';

    setup_fields_t f;
    memset(&f, 0, sizeof f);
    form_field(body, "ssid", f.ssid, sizeof f.ssid);
    /* Picked from the scan list: use the network's name exactly as it was
     * broadcast, whatever its encoding. Typing in the box clears ssid_idx. */
    char pick[4] = {0};
    if (form_field(body, "ssid_idx", pick, sizeof pick) && pick[0]) {
        int i = atoi(pick);
        if (i >= 0 && i < s_scan_count) {
            memcpy(f.ssid, s_scan[i].ssid, sizeof f.ssid);
            f.ssid[sizeof f.ssid - 1] = '\0';
        }
    }
    /* Blank WiFi password means "keep what's stored", so editing just the
     * server via the always-on portal doesn't wipe creds. */
    f.have_pass = form_field(body, "pass", f.pass, sizeof f.pass) && f.pass[0];
    /* Which card the operator submitted. The switch posts it; default to local
     * so a client with no JS (or an older cached page) behaves as before. */
    char mode[8] = {0};
    form_field(body, "mode", mode, sizeof mode);
    setup_mode_parse(mode, &f.mode);
    form_field(body, "server_url",   f.server_url, sizeof f.server_url);
    form_field(body, "pairing_code", f.pairing,    sizeof f.pairing);
    if (f.mode == SETUP_MODE_CLOUD) form_field(body, "cloud_code", f.pairing, sizeof f.pairing);
    form_field(body, "relay_url",    f.relay_url,  sizeof f.relay_url);
    form_field(body, "relay_code",   f.relay_code, sizeof f.relay_code);

    /* Each mode requires only its own field, enforced here as well as by the
     * browser, since the form's `required` attributes are set by JS and a
     * client without it would otherwise submit an empty setup. */
    char err[200];
    if (!setup_fields_check(&f, RELAY_DEFAULT_URL, err, sizeof err)) return render_form(req, err);

    esp_err_t saved = provisioning_apply(&f);
    if (saved == ESP_ERR_INVALID_STATE) return render_form(req, "Failed to write WiFi settings to NVS.");
    if (saved != ESP_OK) return render_form(req, "Failed to write Tesserae settings to NVS.");

    httpd_resp_set_type(req, "text/html; charset=utf-8");
    /* Never cache the setup page. It is regenerated per request -- current
     * config, fresh scan results, live status -- so a cached copy is always
     * stale, and after a firmware update the browser will happily keep
     * showing the OLD form until the user finds a hard refresh. Captive
     * portals get cached aggressively, so say so explicitly. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, must-revalidate");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    httpd_resp_send(req, k_thanks_html, HTTPD_RESP_USE_STRLEN);
    xEventGroupSetBits(s_done, BIT_CREDS_SAVED);
    return ESP_OK;
}

esp_err_t provisioning_apply(const setup_fields_t *f)
{
    if (f->mode == SETUP_MODE_RELAY)
        ESP_LOGI(TAG, "saving ssid='%s' relay='%s' (pairing code set)", f->ssid, f->relay_url);
    else
        ESP_LOGI(TAG, "saving ssid='%s' server='%s'%s", f->ssid, f->server_url,
                 f->pairing[0] ? " (with pairing code)" : "");

    if (wifi_creds_save(f->ssid, f->have_pass ? f->pass : NULL) != ESP_OK) return ESP_ERR_INVALID_STATE;

    /* Changing the server (or supplying a pairing code) invalidates any token
     * bound to the old server: clear token + cached ETag so the device
     * re-onboards cleanly against the new endpoint. */
    bool server_changed = false;
    if (f->mode == SETUP_MODE_RELAY) {
        /* A new relay code re-pairs from scratch: the old mailbox identity,
         * token and frame key are all bound to the previous pairing and would
         * only produce failed GCM tags against a new one. */
        rest_config_clear_relay();
        rest_config_set_relay(f->relay_url, f->relay_code);
        /* Drop any home-server binding: a relay panel must not also try to
         * reach a server it cannot see, or every wake burns a timeout first. */
        rest_config_set_server("");
        rest_config_set_device_token("");
        rest_config_set_frame_etag("");
        rest_config_set_ui_state(0);
    } else {
        server_changed = strcmp(rest_config_get()->server_url, f->server_url) != 0;
        rest_config_set_server(f->server_url);
        if (f->pairing[0]) rest_config_set_pairing(f->pairing);
        /* Leaving relay mode: forget the mailbox so the two transports cannot
         * both look ready. relay_url survives as operator configuration. */
        rest_config_clear_relay();
    }
    if (server_changed || f->pairing[0]) {
        rest_config_set_device_token("");
        rest_config_set_frame_etag("");
        rest_config_set_ui_state(0);   /* re-onboard -> show "Almost done" again */
    }
    return rest_config_save();
}

void provisioning_scan_json(char *out, size_t cap)
{
    size_t o = 0;
    int n = snprintf(out, cap, "[");
    o = n > 0 ? (size_t)n : 0;
    for (int i = 0; i < s_scan_count && o < cap; i++) {
        char e[80];
        setup_json_escape(s_scan[i].ssid, e, sizeof e);
        n = snprintf(out + o, cap - o, "%s{\"ssid\":\"%s\",\"rssi\":%d,\"secure\":%s}",
                     i ? "," : "", e, s_scan[i].rssi, s_scan[i].secure ? "true" : "false");
        if (n < 0 || (size_t)n >= cap - o) { out[o] = '\0'; break; }
        o += (size_t)n;
    }
    if (o + 2 <= cap) { out[o++] = ']'; out[o] = '\0'; }
    else if (cap >= 3) snprintf(out, cap, "[]");
}

bool provisioning_portal_open(void)
{
    return s_done != NULL;
}

bool provisioning_notify_saved(void)
{
    if (!s_done) return false;
    xEventGroupSetBits(s_done, BIT_CREDS_SAVED);
    return true;
}

/* Captive-portal catch-all: redirect anything else to "/" so OS probes land
 * on the form. Only registered in AP mode -- in STA mode we don't want to
 * hijack arbitrary LAN requests. */
static esp_err_t h_catchall(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

/* ---------- lifecycle helpers ---------- */

/* Pre-AP scan: bring up STA briefly to populate s_scan[], then stop so
 * start_ap() can take over the radio. Failures are non-fatal -- the form
 * still works, just without the picker. */
static void do_wifi_scan(void)
{
    /* The STA netif may not exist yet (provisioning is usually called before
     * any STA connect attempt). Create it if missing -- harmless if it does. */
    if (!esp_netif_get_handle_from_ifkey("WIFI_STA_DEF")) {
        esp_netif_create_default_wifi_sta();
    }

    s_scan_count = 0;

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) { ESP_LOGW(TAG, "scan set_mode: %s", esp_err_to_name(err)); return; }
    err = esp_wifi_start();
    epd_light_sleep_set_wifi(true);
    if (err != ESP_OK) { ESP_LOGW(TAG, "scan wifi_start: %s", esp_err_to_name(err)); return; }

    /* esp_wifi_start() is asynchronous: the STA is not scannable until the
     * WIFI_EVENT_STA_START has been processed. Calling scan_start before that
     * returns ESP_ERR_WIFI_STATE (races ahead on faster-booting boards, e.g.
     * the E1002). Retry briefly until the STA is ready (~1.5 s cap). */
    /* Active scan with a short per-channel dwell: this runs on the critical
     * path before the AP comes up (see provisioning_begin), so keep it fast.
     * Active (probe-request) at 30-80 ms/channel is ~0.5-1 s vs the passive
     * default's ~2-3 s -- the picker is a convenience, not worth a slow AP.
     * The fast dwell is unavailable while the BT controller is up, though; the
     * driver requires its own there (see wifi_bt_coex_active). */
    wifi_scan_config_t cfg = { .scan_type = WIFI_SCAN_TYPE_ACTIVE };
    if (!wifi_bt_coex_active()) {
        cfg.scan_time.active.min = 30;
        cfg.scan_time.active.max = 80;
    }
    err = ESP_ERR_WIFI_STATE;
    for (int attempt = 0; attempt < 15 && err == ESP_ERR_WIFI_STATE; attempt++) {
        err = esp_wifi_scan_start(&cfg, /* block */ true);
        if (err == ESP_ERR_WIFI_STATE) vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan_start: %s", esp_err_to_name(err));
        esp_wifi_stop();
        epd_light_sleep_set_wifi(false);
        return;
    }

    /* Count first: esp_wifi_scan_get_ap_records() frees the scan result, so a
     * get_ap_num() afterwards reports 0. */
    uint16_t total = 0;
    esp_wifi_scan_get_ap_num(&total);
    uint16_t n = SCAN_MAX;
    wifi_ap_record_t records[SCAN_MAX];
    esp_wifi_scan_get_ap_records(&n, records);

    /* Only the strongest SCAN_MAX records are read, so state the real total:
     * otherwise "the SSID is not in the picker" is ambiguous between "not on
     * the air" and "ranked below the cutoff" -- and it is read as the first
     * when the user is looking for a network that just will not connect.
     * These two lines carry no network names. */
    if (total > 0)
        ESP_LOGI(TAG, "scan: %u AP(s) visible, reading the strongest %u", total, SCAN_MAX);
    if (total > n)
        ESP_LOGW(TAG, "scan: list truncated, %u of %u entries read", n, total);

    for (int i = 0; i < (int)n && s_scan_count < SCAN_MAX; i++) {
        const char *ssid = (const char *)records[i].ssid;
        if (!ssid[0]) continue;   /* skip hidden */
        /* Every raw hit, channel included, before the dedupe below: it is what
         * separates "the AP is on a channel this radio cannot use" from "the
         * AP is out of range". Debug level on purpose. These are the
         * neighbours' network names, and anything at the default level lands
         * in the log ring that a server-requested upload sends (log_capture.c),
         * where the redaction does not cover SSIDs. A debug build shows them. */
        ESP_LOGD(TAG, "scan: '%.32s' ch=%u rssi=%d auth=%d",
                 ssid, records[i].primary, records[i].rssi, (int)records[i].authmode);
        /* Dedupe: same SSID on multiple APs (mesh / band-steering) collapses
         * to the strongest seen entry, since esp_wifi orders by RSSI desc. */
        bool dup = false;
        for (int j = 0; j < s_scan_count; j++) {
            if (strcmp(s_scan[j].ssid, ssid) == 0) { dup = true; break; }
        }
        if (dup) continue;
        strncpy(s_scan[s_scan_count].ssid, ssid, 32);
        s_scan[s_scan_count].ssid[32] = '\0';
        s_scan[s_scan_count].rssi = records[i].rssi;
        s_scan[s_scan_count].secure = (records[i].authmode != WIFI_AUTH_OPEN);
        /* Non-ASCII names logged as hex too, so a serial log tells a UTF-8
         * name from a GBK one. */
        for (const char *c = ssid; *c; c++) {
            if ((unsigned char)*c >= 0x80) {
                char hex[65] = {0};
                for (int k = 0; ssid[k] && k < 32; k++) snprintf(hex + 2 * k, 3, "%02x", (unsigned char)ssid[k]);
                ESP_LOGI(TAG, "scan: non-ASCII ssid bytes %s", hex);
                break;
            }
        }
        s_scan_count++;
    }
    ESP_LOGI(TAG, "scan: %d unique nearby networks", s_scan_count);

    esp_wifi_stop();
    epd_light_sleep_set_wifi(false);
}

static void start_ap(void)
{
    if (!s_ap_netif) s_ap_netif = esp_netif_create_default_wifi_ap();

    wifi_config_t wc = {
        .ap = {
            .channel = 1,
            .max_connection = 4,
            .authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strncpy((char *)wc.ap.ssid,     PROVISION_AP_SSID, sizeof(wc.ap.ssid) - 1);
    strncpy((char *)wc.ap.password, PROVISION_AP_PASS, sizeof(wc.ap.password) - 1);
    wc.ap.ssid_len = strlen(PROVISION_AP_SSID);
    if (strlen(PROVISION_AP_PASS) < 8) wc.ap.authmode = WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wc));
    ESP_ERROR_CHECK(esp_wifi_start());
    epd_light_sleep_set_wifi(true);

    /* Log the passphrase too. It is a fixed compile-time value that is already
     * public, so this leaks nothing, and anyone with a serial console is
     * usually here because they could not get onto the AP. */
    if (wc.ap.authmode == WIFI_AUTH_OPEN)
        ESP_LOGI(TAG, "AP up: ssid=%s (open) ip=192.168.4.1", PROVISION_AP_SSID);
    else
        ESP_LOGI(TAG, "AP up: ssid=%s pass=%s ip=192.168.4.1",
                 PROVISION_AP_SSID, PROVISION_AP_PASS);
}

static void start_http(bool captive)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_uri_handlers = 6;
    /* render_form holds ~5.5 KB of locals at once (status, picker, two form
     * snprintf buffers, four escape buffers); plus snprintf/httpd internals
     * and IDF framework overhead the task wants ~14 KB to stay safe.
     * Anything tighter trips "stack overflow in task httpd" when a captive
     * portal request comes in. */
    cfg.stack_size = 16384;

    ESP_ERROR_CHECK(httpd_start(&s_httpd, &cfg));

    httpd_uri_t root = { .uri = "/",     .method = HTTP_GET,  .handler = h_root };
    httpd_uri_t save = { .uri = "/save", .method = HTTP_POST, .handler = h_save };
    httpd_register_uri_handler(s_httpd, &root);
    httpd_register_uri_handler(s_httpd, &save);
    if (captive) {
        httpd_uri_t any = { .uri = "/*", .method = HTTP_GET, .handler = h_catchall };
        httpd_register_uri_handler(s_httpd, &any);
    }
}

static void start_mdns(const char *device_id)
{
    char host[48];
    snprintf(host, sizeof host, "tesserae-%s", device_id);
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mdns init failed; settings page only reachable by IP");
        return;
    }
    mdns_hostname_set(host);
    mdns_instance_name_set("Tesserae settings");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    s_mdns_up = true;
    ESP_LOGI(TAG, "mdns up: http://%s.local/", host);
}

static void stop_mdns(void)
{
    if (s_mdns_up) { mdns_free(); s_mdns_up = false; }
}

/* ---------- AP-idle tracker ---------- */

/* WiFi event handler for SoftAP STA join/leave. Each join bumps the client
 * counter (and disables the idle deadline while >=1 STA is associated);
 * each leave decrements it and, if no STAs are left, restarts the
 * PROVISION_PORTAL_TIMEOUT_S idle window. */
static void on_ap_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base != WIFI_EVENT) return;

    if (id == WIFI_EVENT_AP_STACONNECTED) {
        s_ap_clients++;
        s_idle_deadline_us = 0;   /* clients present -> no idle timeout */
        ESP_LOGI(TAG, "AP STA connected (clients=%d); idle timer paused",
                 s_ap_clients);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        if (s_ap_clients > 0) s_ap_clients--;
        if (s_ap_clients == 0) {
            s_idle_deadline_us = esp_timer_get_time() +
                (int64_t)PROVISION_PORTAL_TIMEOUT_S * 1000000LL;
            ESP_LOGI(TAG, "AP STA disconnected (no clients); "
                          "idle countdown restarted (%ds)",
                     PROVISION_PORTAL_TIMEOUT_S);
        } else {
            ESP_LOGI(TAG, "AP STA disconnected (clients=%d)", s_ap_clients);
        }
    }
}

static void idle_tracker_install(void)
{
    s_ap_clients = 0;
    s_idle_deadline_us = esp_timer_get_time() +
        (int64_t)PROVISION_PORTAL_TIMEOUT_S * 1000000LL;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &on_ap_event, NULL, &s_ap_evt_handle));
}

static void idle_tracker_uninstall(void)
{
    if (s_ap_evt_handle) {
        esp_event_handler_instance_unregister(
            WIFI_EVENT, ESP_EVENT_ANY_ID, s_ap_evt_handle);
        s_ap_evt_handle = NULL;
    }
}

/* ---------- public API ---------- */

void provisioning_begin(void)
{
    s_done = xEventGroupCreate();

    /* Quick STA scan first so the form can offer a click-to-fill picker of
     * nearby networks; runs only on the captive-portal path (not the
     * always-on settings editor, where we're already STA-associated). Must
     * precede start_ap(), which takes the radio. */
    do_wifi_scan();

    start_ap();
    buttons_poll_init();
#ifdef TESSERAE_BLE_SETUP_AVAILABLE
    if (xTaskCreate(ble_switch_button_task, "ble_switch_btn", 2048, NULL, 4,
                    &s_button_task) != pdPASS) {
        s_button_task = NULL;
        ESP_LOGE(TAG, "could not start Refresh-to-BLE button monitor");
    }
#endif
    idle_tracker_install();
    start_http(/* captive */ true);
    xTaskCreate(dns_hijack_task, "dns_hijack", 4096, NULL, 5, &s_dns_task);

    ESP_LOGI(TAG, "captive portal up; %ds idle timeout (resets on each STA join)",
             PROVISION_PORTAL_TIMEOUT_S);
    memory_diag("portal ready");
}

provisioning_result_t provisioning_serve(bool outage_portal)
{
    const int64_t budget_end = esp_timer_get_time() +
        (int64_t)PROVISION_PORTAL_TIMEOUT_S * 1000000LL;
    /* The save handler and physical-button monitor run in their own tasks, so
     * either event can already be waiting after the slow panel splash. */
    EventBits_t bits = 0;
    while (1) {
        bits = xEventGroupWaitBits(s_done, BIT_CREDS_SAVED | BIT_BLE_REQUESTED,
                                   pdFALSE, pdFALSE, pdMS_TO_TICKS(1000));
        if (bits & (BIT_CREDS_SAVED | BIT_BLE_REQUESTED)) break;

        if (outage_portal && esp_timer_get_time() >= budget_end) {
            ESP_LOGW(TAG, "Wi-Fi outage portal reached %ds limit", PROVISION_PORTAL_TIMEOUT_S);
            break;
        }
        if (s_idle_deadline_us != 0 &&
            esp_timer_get_time() > s_idle_deadline_us) {
            ESP_LOGW(TAG, "captive portal idle for %ds with no client; giving up",
                     PROVISION_PORTAL_TIMEOUT_S);
            break;
        }
    }

    /* Give the browser a beat to render the "saved" page before we tear AP
     * down. A BLE switch tears it down immediately so the next radio mode can
     * start without competing with the SoftAP. */
    if (bits & BIT_CREDS_SAVED) vTaskDelay(pdMS_TO_TICKS(500));

    if (bits & BIT_BLE_REQUESTED) {
        ESP_LOGI(TAG, "Refresh held for %d s; requesting BLE setup (button stack min=%u)",
                 BLE_MAINTENANCE_HOLD_S,
                 s_button_task ? (unsigned)uxTaskGetStackHighWaterMark(s_button_task) : 0);
    }

    idle_tracker_uninstall();

    if (s_button_task) { vTaskDelete(s_button_task); s_button_task = NULL; }
    if (s_dns_task) { vTaskDelete(s_dns_task); s_dns_task = NULL; }
    if (s_dns_sock >= 0) { close(s_dns_sock); s_dns_sock = -1; }
    if (s_httpd)    { httpd_stop(s_httpd);     s_httpd = NULL; }
    esp_wifi_stop();
    epd_light_sleep_set_wifi(false);
    memory_diag("portal stopped");

    provisioning_result_t result = PROVISIONING_RESULT_TIMEOUT;
    if (bits & BIT_CREDS_SAVED) result = PROVISIONING_RESULT_SAVED;
    else if (bits & BIT_BLE_REQUESTED) result = PROVISIONING_RESULT_BLE_REQUESTED;
    vEventGroupDelete(s_done);
    s_done = NULL;
    return result;
}

provisioning_result_t provisioning_run_blocking(void)
{
    provisioning_begin();
    return provisioning_serve(false);
}

esp_err_t settings_server_run_blocking(void)
{
    s_done = xEventGroupCreate();

    const char *device_id = rest_config_device_id();

    start_http(/* captive */ false);
    start_mdns(device_id);

    char ip[16] = {0};
    wifi_manager_get_sta_ip(ip, sizeof ip);
    ESP_LOGI(TAG, "settings server up at http://tesserae-%s.local/ (http://%s/); "
                  "up to %ds before sleep", device_id, ip[0] ? ip : "?",
             PROVISION_PORTAL_TIMEOUT_S);

    EventBits_t bits = xEventGroupWaitBits(
        s_done, BIT_CREDS_SAVED, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(PROVISION_PORTAL_TIMEOUT_S * 1000));

    vTaskDelay(pdMS_TO_TICKS(500));   /* let the "saved" page flush */

    stop_mdns();
    if (s_httpd) { httpd_stop(s_httpd); s_httpd = NULL; }

    return (bits & BIT_CREDS_SAVED) ? ESP_OK : ESP_ERR_TIMEOUT;
}
