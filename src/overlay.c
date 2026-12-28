/* overlay.c -- pure overlay logic. See overlay.h. Host-testable: no ESP-IDF. */

#include "overlay.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

/* ---------- small helpers ---------- */

static bool copy_str(char *dst, size_t cap, const cJSON *item)
{
    if (!cJSON_IsString(item) || !item->valuestring || !item->valuestring[0])
        return false;
    if (strlen(item->valuestring) >= cap) return false;
    strcpy(dst, item->valuestring);
    return true;
}

static bool digest16_ok(const char *s)
{
    if (!s) return false;
    for (int i = 0; i < OVERLAY_DIGEST_HEX; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return s[OVERLAY_DIGEST_HEX] == '\0';
}

/* Read x/y/w/h; clamp to panel. False = malformed or fully off-panel. */
static bool parse_rect(const cJSON *o, int pw, int ph,
                       int *x, int *y, int *w, int *h)
{
    const cJSON *jx = cJSON_GetObjectItemCaseSensitive(o, "x");
    const cJSON *jy = cJSON_GetObjectItemCaseSensitive(o, "y");
    const cJSON *jw = cJSON_GetObjectItemCaseSensitive(o, "w");
    const cJSON *jh = cJSON_GetObjectItemCaseSensitive(o, "h");
    if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) ||
        !cJSON_IsNumber(jw) || !cJSON_IsNumber(jh)) return false;
    int rx = (int)jx->valuedouble, ry = (int)jy->valuedouble;
    int rw = (int)jw->valuedouble, rh = (int)jh->valuedouble;
    if (rw <= 0 || rh <= 0) return false;
    /* Never draw outside the panel: clamp, drop if nothing remains. */
    if (rx < 0) { rw += rx; rx = 0; }
    if (ry < 0) { rh += ry; ry = 0; }
    if (rx + rw > pw) rw = pw - rx;
    if (ry + rh > ph) rh = ph - ry;
    if (rw <= 0 || rh <= 0) return false;
    *x = rx; *y = ry; *w = rw; *h = rh;
    return true;
}

/* ---------- spec parse ---------- */

bool overlay_spec_parse(const char *json, size_t len,
                        int panel_w, int panel_h, overlay_spec_t *out)
{
    memset(out, 0, sizeof *out);
    if (!json || !len || panel_w <= 0 || panel_h <= 0) return false;

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return false;

    bool ok = false;
    do {
        const cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schema");
        if (!cJSON_IsNumber(schema) || (int)schema->valuedouble != OVERLAY_SCHEMA)
            break;
        if (!copy_str(out->frame_digest, sizeof out->frame_digest,
                      cJSON_GetObjectItemCaseSensitive(root, "frame_digest")) ||
            !digest16_ok(out->frame_digest))
            break;

        /* Atlases first so slots can validate their references. Each list is
         * independent and optional (rect-only specs are valid). */
        const cJSON *atlases = cJSON_GetObjectItemCaseSensitive(root, "atlases");
        if (cJSON_IsArray(atlases)) {
            const cJSON *ja;
            cJSON_ArrayForEach(ja, atlases) {
                if (out->n_atlases >= OVERLAY_MAX_ATLASES) break;
                overlay_atlas_t *a = &out->atlases[out->n_atlases];
                memset(a, 0, sizeof *a);
                if (!copy_str(a->id, sizeof a->id,
                              cJSON_GetObjectItemCaseSensitive(ja, "id")) ||
                    !copy_str(a->digest, sizeof a->digest,
                              cJSON_GetObjectItemCaseSensitive(ja, "digest")) ||
                    !digest16_ok(a->digest) ||
                    !copy_str(a->url, sizeof a->url,
                              cJSON_GetObjectItemCaseSensitive(ja, "url")))
                    continue;   /* drop malformed atlas */
                const cJSON *jh = cJSON_GetObjectItemCaseSensitive(ja, "height");
                if (!cJSON_IsNumber(jh) || (int)jh->valuedouble <= 0) continue;
                a->height = (int)jh->valuedouble;

                char fmt[16] = {0};
                copy_str(fmt, sizeof fmt,
                         cJSON_GetObjectItemCaseSensitive(ja, "format"));
                if (strcmp(fmt, "4bpp-gray") == 0)   a->bpp = 4;
                else if (strcmp(fmt, "1bpp") == 0)   a->bpp = 1;
                else continue;   /* unknown format: drop */

                const cJSON *glyphs = cJSON_GetObjectItemCaseSensitive(ja, "glyphs");
                if (!cJSON_IsObject(glyphs)) continue;
                long wsum = 0;
                const cJSON *jg;
                cJSON_ArrayForEach(jg, glyphs) {
                    if (a->n_glyphs >= OVERLAY_MAX_GLYPHS) break;
                    /* key must be a single-byte char */
                    if (!jg->string || strlen(jg->string) != 1) continue;
                    const cJSON *gx = cJSON_GetObjectItemCaseSensitive(jg, "x");
                    const cJSON *gw = cJSON_GetObjectItemCaseSensitive(jg, "w");
                    if (!cJSON_IsNumber(gx) || !cJSON_IsNumber(gw)) continue;
                    int vx = (int)gx->valuedouble, vw = (int)gw->valuedouble;
                    if (vx < 0 || vw <= 0 || vx + vw > 0xFFFF) continue;
                    overlay_glyph_t *g = &a->glyphs[a->n_glyphs++];
                    g->ch = jg->string[0];
                    g->x = (uint16_t)vx;
                    g->w = (uint16_t)vw;
                    wsum += vw;
                    if (vx + vw > a->strip_w) a->strip_w = vx + vw;
                }
                if (a->n_glyphs == 0) continue;   /* atlas with no glyphs: drop */
                a->mean_w = (int)(wsum / a->n_glyphs);
                if (a->mean_w < 1) a->mean_w = 1;
                out->n_atlases++;
            }
        }

        const cJSON *targets = cJSON_GetObjectItemCaseSensitive(root, "targets");
        if (cJSON_IsArray(targets)) {
            const cJSON *jt;
            cJSON_ArrayForEach(jt, targets) {
                if (out->n_targets >= OVERLAY_MAX_TARGETS) break;
                overlay_target_t *t = &out->targets[out->n_targets];
                memset(t, 0, sizeof *t);
                if (!copy_str(t->id, sizeof t->id,
                              cJSON_GetObjectItemCaseSensitive(jt, "id")))
                    continue;
                if (!parse_rect(jt, panel_w, panel_h, &t->x, &t->y, &t->w, &t->h))
                    continue;
                char echo[12] = {0};
                copy_str(echo, sizeof echo,
                         cJSON_GetObjectItemCaseSensitive(jt, "echo"));
                if (strcmp(echo, "invert") != 0) continue;   /* schema 1: invert only */
                t->echo = OVERLAY_ECHO_INVERT;
                out->n_targets++;
            }
        }

        const cJSON *slots = cJSON_GetObjectItemCaseSensitive(root, "slots");
        if (cJSON_IsArray(slots)) {
            const cJSON *js;
            cJSON_ArrayForEach(js, slots) {
                if (out->n_slots >= OVERLAY_MAX_SLOTS) break;
                overlay_slot_t *sl = &out->slots[out->n_slots];
                memset(sl, 0, sizeof *sl);
                if (!copy_str(sl->id, sizeof sl->id,
                              cJSON_GetObjectItemCaseSensitive(js, "id")) ||
                    !copy_str(sl->key, sizeof sl->key,
                              cJSON_GetObjectItemCaseSensitive(js, "key")) ||
                    !copy_str(sl->atlas_id, sizeof sl->atlas_id,
                              cJSON_GetObjectItemCaseSensitive(js, "atlas")))
                    continue;
                if (!parse_rect(js, panel_w, panel_h, &sl->x, &sl->y, &sl->w, &sl->h))
                    continue;
                /* Slot must reference a parsed atlas. */
                if (!overlay_find_atlas(out, sl->atlas_id)) continue;
                char al[12] = {0};
                copy_str(al, sizeof al, cJSON_GetObjectItemCaseSensitive(js, "align"));
                sl->align = (strcmp(al, "right") == 0)  ? OVERLAY_ALIGN_RIGHT
                          : (strcmp(al, "center") == 0) ? OVERLAY_ALIGN_CENTER
                                                        : OVERLAY_ALIGN_LEFT;
                out->n_slots++;
            }
        }

        /* A spec with nothing usable in it is not a spec. */
        ok = (out->n_targets + out->n_slots) > 0;
    } while (0);

    cJSON_Delete(root);
    if (!ok) memset(out, 0, sizeof *out);
    return ok;
}

bool overlay_spec_matches(const overlay_spec_t *s, const char *d)
{
    return s && d && s->frame_digest[0] && strcmp(s->frame_digest, d) == 0;
}

const overlay_target_t *overlay_hit_target(const overlay_spec_t *s, int x, int y)
{
    if (!s) return NULL;
    for (int i = 0; i < s->n_targets; i++) {
        const overlay_target_t *t = &s->targets[i];
        if (x >= t->x && x < t->x + t->w && y >= t->y && y < t->y + t->h)
            return t;
    }
    return NULL;
}

overlay_atlas_t *overlay_find_atlas(overlay_spec_t *s, const char *id)
{
    if (!s || !id || !id[0]) return NULL;
    for (int i = 0; i < s->n_atlases; i++)
        if (strcmp(s->atlases[i].id, id) == 0) return &s->atlases[i];
    return NULL;
}

const overlay_glyph_t *overlay_glyph(const overlay_atlas_t *a, char ch)
{
    if (!a) return NULL;
    for (int i = 0; i < a->n_glyphs; i++)
        if (a->glyphs[i].ch == ch) return &a->glyphs[i];
    return NULL;
}

int overlay_text_width(const overlay_atlas_t *a, const char *text)
{
    if (!a || !text) return 0;
    int w = 0;
    for (const char *p = text; *p; p++) {
        const overlay_glyph_t *g = overlay_glyph(a, *p);
        w += g ? g->w : a->mean_w;
    }
    return w;
}

/* ---------- values document ---------- */

uint32_t overlay_values_apply(overlay_spec_t *s, const char *json, size_t len,
                              int64_t *last_seq)
{
    if (!s || !json || !len) return 0;
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return 0;

    uint32_t changed = 0;
    do {
        const cJSON *seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
        if (!cJSON_IsNumber(seq)) break;
        int64_t sq = (int64_t)seq->valuedouble;
        /* Newest seq wins; equal seq = no repaint. */
        if (*last_seq >= 0 && sq <= *last_seq) break;

        const cJSON *values = cJSON_GetObjectItemCaseSensitive(root, "values");
        if (!cJSON_IsObject(values)) break;
        *last_seq = sq;

        for (int i = 0; i < s->n_slots; i++) {
            overlay_slot_t *sl = &s->slots[i];
            const cJSON *v = cJSON_GetObjectItemCaseSensitive(values, sl->key);
            if (!cJSON_IsString(v) || !v->valuestring) continue;
            char nv[OVERLAY_VALUE_CAP];
            /* Pre-formatted display string; firmware applies zero formatting
             * (over-long strings are truncated, then clipped at blit time). */
            snprintf(nv, sizeof nv, "%s", v->valuestring);
            if (strcmp(nv, sl->value) != 0) {
                strcpy(sl->value, nv);
                changed |= (1u << i);
            }
        }
    } while (0);

    cJSON_Delete(root);
    return changed;
}

/* ---------- framebuffer operations ---------- */

/* Pixel accessors for packed 4bpp (high nibble = even column, as the whole
 * codebase uses), 2bpp (4 px/byte, MSB pair = leftmost, 0 = black .. 3 =
 * white, the esp32_gray2_bin wire format) and 1bpp (MSB = leftmost, 1 =
 * white). */
static inline uint8_t px_get(const uint8_t *fb, int fb_w, int bpp, int x, int y)
{
    if (bpp == 4) {
        uint8_t b = fb[(size_t)y * (fb_w / 2) + x / 2];
        return (x & 1) ? (b & 0x0F) : (b >> 4);
    }
    if (bpp == 2) {
        uint8_t b = fb[(size_t)y * (fb_w / 4) + x / 4];
        return (uint8_t)((b >> ((3 - (x & 3)) * 2)) & 0x3);
    }
    uint8_t b = fb[(size_t)y * (fb_w / 8) + x / 8];
    return (uint8_t)((b >> (7 - (x & 7))) & 1);
}

static inline void px_set(uint8_t *fb, int fb_w, int bpp, int x, int y, uint8_t v)
{
    if (bpp == 4) {
        uint8_t *b = &fb[(size_t)y * (fb_w / 2) + x / 2];
        if (x & 1) *b = (uint8_t)((*b & 0xF0) | (v & 0x0F));
        else       *b = (uint8_t)((*b & 0x0F) | (uint8_t)(v << 4));
        return;
    }
    if (bpp == 2) {
        uint8_t *b = &fb[(size_t)y * (fb_w / 4) + x / 4];
        int sh = (3 - (x & 3)) * 2;
        *b = (uint8_t)((*b & ~(0x3 << sh)) | ((v & 0x3) << sh));
        return;
    }
    uint8_t *b = &fb[(size_t)y * (fb_w / 8) + x / 8];
    uint8_t bit = (uint8_t)(0x80 >> (x & 7));
    if (v) *b |= bit; else *b &= (uint8_t)~bit;
}

/* Full-white value at a depth: the top of each scale. */
static inline uint8_t px_max(int bpp) { return (bpp == 4) ? 0xF : (bpp == 2) ? 0x3 : 1; }

/* Rescale a level from one depth to another (atlases arrive 4bpp from the
 * server whatever the panel is; a 1bpp atlas is a legacy shape). */
static inline uint8_t px_rescale(uint8_t v, int from_bpp, int to_bpp)
{
    if (from_bpp == to_bpp) return v;
    if (from_bpp == 1) return v ? px_max(to_bpp) : 0;
    if (to_bpp == 1)   return (v >= (px_max(from_bpp) + 1) / 2) ? 1 : 0;
    if (from_bpp == 4 && to_bpp == 2) return (uint8_t)(v >> 2);
    if (from_bpp == 2 && to_bpp == 4) return (uint8_t)(v * 5);
    return v;
}

void overlay_invert_rect(uint8_t *fb, int fb_w, int fb_h, int bpp,
                         int x, int y, int w, int h)
{
    if (!fb || w <= 0 || h <= 0) return;
    if (x < 0 || y < 0 || x + w > fb_w || y + h > fb_h) return;
    uint8_t maxv = px_max(bpp);
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++)
            px_set(fb, fb_w, bpp, xx, yy,
                   (uint8_t)(maxv - px_get(fb, fb_w, bpp, xx, yy)));
}

/* Copy a rect from base into fb (slot background restore). */
static void restore_rect(uint8_t *fb, const uint8_t *base, int fb_w, int bpp,
                         int x, int y, int w, int h)
{
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++)
            px_set(fb, fb_w, bpp, xx, yy, px_get(base, fb_w, bpp, xx, yy));
}

void overlay_draw_slot(uint8_t *fb, const uint8_t *base, int fb_w, int fb_h,
                       int bpp, const overlay_slot_t *slot,
                       const overlay_atlas_t *atlas)
{
    if (!fb || !base || !slot) return;
    (void)fb_h;   /* slot rects were clamped at parse time */

    restore_rect(fb, base, fb_w, bpp, slot->x, slot->y, slot->w, slot->h);
    if (!atlas || !atlas->bits || !slot->value[0]) return;

    int text_w = overlay_text_width(atlas, slot->value);
    int cx = slot->x;
    if (slot->align == OVERLAY_ALIGN_RIGHT)       cx = slot->x + slot->w - text_w;
    else if (slot->align == OVERLAY_ALIGN_CENTER) cx = slot->x + (slot->w - text_w) / 2;
    if (cx < slot->x) cx = slot->x;   /* over-long text: clip at the slot */

    int blit_h = atlas->height < slot->h ? atlas->height : slot->h;

    for (const char *p = slot->value; *p; p++) {
        const overlay_glyph_t *g = overlay_glyph(atlas, *p);
        int gw = g ? g->w : atlas->mean_w;   /* missing char: blank advance */
        if (g) {
            for (int gy = 0; gy < blit_h; gy++) {
                for (int gx = 0; gx < gw; gx++) {
                    int dx = cx + gx;
                    if (dx >= slot->x + slot->w) break;   /* clip right */
                    uint8_t v = px_get(atlas->bits, atlas->strip_w, atlas->bpp,
                                       g->x + gx, gy);
                    /* The server packs atlases 4bpp whatever the panel is
                     * (a 1bpp atlas is a legacy shape); land the level on
                     * the panel's own scale so a mismatch degrades instead
                     * of breaking. */
                    v = px_rescale(v, atlas->bpp, bpp);
                    px_set(fb, fb_w, bpp, dx, slot->y + gy, v);
                }
            }
        }
        cx += gw;
        if (cx >= slot->x + slot->w) break;
    }
}

/* ---------- patch documents (schema 2) ---------- */

bool overlay_frame_stale(const char *json, size_t len,
                         char *out_digest, size_t cap)
{
    if (!json || !len || !out_digest || cap <= OVERLAY_DIGEST_HEX) return false;
    out_digest[0] = '\0';

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return false;

    bool ok = false;
    const cJSON *stale = cJSON_GetObjectItemCaseSensitive(root, "stale");
    if (cJSON_IsTrue(stale)) {
        char digest[OVERLAY_DIGEST_HEX + 1] = {0};
        /* The digest is not optional: without it there is nothing to
         * compare against the glass, and a bare flag would refetch on
         * every poll of the window. */
        if (copy_str(digest, sizeof digest,
                     cJSON_GetObjectItemCaseSensitive(root, "frame_digest")) &&
            digest16_ok(digest)) {
            strcpy(out_digest, digest);
            ok = true;
        }
    }

    cJSON_Delete(root);
    return ok;
}

static bool patch_rect_ok(const overlay_patch_rect_t *r, int pw, int ph,
                          int bpp, uint32_t blob_bytes)
{
    if (r->w <= 0 || r->h <= 0) return false;
    if (r->x < 0 || r->y < 0 || r->x > pw - r->w || r->y > ph - r->h)
        return false;                          /* hard rule: never clip */
    int px_per_byte = 8 / bpp;
    if (r->x % px_per_byte || r->w % px_per_byte)
        return false;                          /* byte-boundary guarantee */
    uint64_t row_bytes = (uint64_t)r->w * bpp / 8;
    uint64_t need = row_bytes * (uint64_t)r->h;
    if ((uint64_t)r->len != need) return false;
    if ((uint64_t)r->offset + need > blob_bytes) return false;
    return true;
}

bool overlay_patch_parse(const char *json, size_t len, int panel_w,
                         int panel_h, int bpp, overlay_patch_doc_t *out)
{
    memset(out, 0, sizeof *out);
    if (!json || !len || panel_w <= 0 || panel_h <= 0) return false;
    if (bpp != 4 && bpp != 1 && bpp != 2) return false;

    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) return false;

    /* /frame/data wraps the document as "patches"; status delivers it bare. */
    const cJSON *doc = cJSON_GetObjectItemCaseSensitive(root, "patches");
    if (!cJSON_IsObject(doc)) doc = root;

    bool ok = false;
    do {
        const cJSON *schema = cJSON_GetObjectItemCaseSensitive(doc, "schema");
        if (!cJSON_IsNumber(schema) ||
            (int)schema->valuedouble != OVERLAY_PATCH_SCHEMA) break;

        if (!copy_str(out->frame_digest, sizeof out->frame_digest,
                      cJSON_GetObjectItemCaseSensitive(doc, "frame_digest")) ||
            !digest16_ok(out->frame_digest)) break;

        const cJSON *seq = cJSON_GetObjectItemCaseSensitive(doc, "seq");
        if (!cJSON_IsNumber(seq) || seq->valuedouble < 0) break;
        out->seq = (int64_t)seq->valuedouble;

        char fmt[16] = {0};
        copy_str(fmt, sizeof fmt, cJSON_GetObjectItemCaseSensitive(doc, "format"));
        if (strcmp(fmt, "fb-rect") != 0) break;

        if (!copy_str(out->url, sizeof out->url,
                      cJSON_GetObjectItemCaseSensitive(doc, "url"))) break;

        const cJSON *bytes = cJSON_GetObjectItemCaseSensitive(doc, "bytes");
        if (!cJSON_IsNumber(bytes) || bytes->valuedouble < 1 ||
            bytes->valuedouble > OVERLAY_PATCH_BLOB_MAX) break;
        out->bytes = (uint32_t)bytes->valuedouble;

        const cJSON *rects = cJSON_GetObjectItemCaseSensitive(doc, "rects");
        if (!cJSON_IsArray(rects)) break;
        int n = cJSON_GetArraySize(rects);
        if (n < 1 || n > OVERLAY_MAX_PATCH_RECTS) break;

        bool rects_ok = true;
        for (int i = 0; i < n && rects_ok; i++) {
            const cJSON *jr = cJSON_GetArrayItem(rects, i);
            overlay_patch_rect_t *r = &out->rects[i];
            const cJSON *jx = cJSON_GetObjectItemCaseSensitive(jr, "x");
            const cJSON *jy = cJSON_GetObjectItemCaseSensitive(jr, "y");
            const cJSON *jw = cJSON_GetObjectItemCaseSensitive(jr, "w");
            const cJSON *jh = cJSON_GetObjectItemCaseSensitive(jr, "h");
            const cJSON *jo = cJSON_GetObjectItemCaseSensitive(jr, "offset");
            const cJSON *jl = cJSON_GetObjectItemCaseSensitive(jr, "len");
            if (!cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) ||
                !cJSON_IsNumber(jw) || !cJSON_IsNumber(jh) ||
                !cJSON_IsNumber(jo) || !cJSON_IsNumber(jl) ||
                jo->valuedouble < 0 || jl->valuedouble < 0) {
                rects_ok = false;
                break;
            }
            r->x = (int)jx->valuedouble;      r->y = (int)jy->valuedouble;
            r->w = (int)jw->valuedouble;      r->h = (int)jh->valuedouble;
            r->offset = (uint32_t)jo->valuedouble;
            r->len    = (uint32_t)jl->valuedouble;
            if (!patch_rect_ok(r, panel_w, panel_h, bpp, out->bytes))
                rects_ok = false;
        }
        if (!rects_ok) break;
        out->n_rects = n;
        ok = true;
    } while (0);

    cJSON_Delete(root);
    if (!ok) memset(out, 0, sizeof *out);
    return ok;
}

bool overlay_patch_fast_2bpp(const overlay_patch_doc_t *doc, const uint8_t *fb,
                            int width, int height, const uint8_t *blob,
                            size_t len, bool partial_greys)
{
    if (!doc || !fb || !blob || width <= 0 || width % 4 || height <= 0 ||
        len != doc->bytes || doc->n_rects < 1 || doc->n_rects > OVERLAY_MAX_PATCH_RECTS)
        return false;

    /* One third of the panel, counting overlaps twice. The enclosing
     * window can be much larger for clocks and sensors at opposite ends. */
    int64_t area = 0;
    for (int i = 0; i < doc->n_rects; i++) {
        const overlay_patch_rect_t *r = &doc->rects[i];
        if (!patch_rect_ok(r, width, height, 2, doc->bytes)) return false;
        area += (int64_t)r->w * r->h;
        if (area * 3 > (int64_t)width * height) return false;
        if (partial_greys) continue;

        /* A two-tone shadow only records black and white. Unchanged
         * anti-aliased pixels are fine, but a change to or from either
         * middle grey cannot be represented by this partial. */
        const uint8_t *src = blob + r->offset;
        for (int y = 0; y < r->h; y++) {
            const uint8_t *dst = fb + (size_t)(r->y + y) * (width / 4) + r->x / 4;
            for (int x = 0; x < r->w / 4; x++) {
                unsigned old = dst[x], next = *src++;
                if (old == next) continue;
                for (int k = 0; k < 4; k++, old >>= 2, next >>= 2) {
                    unsigned a = old & 3, b = next & 3;
                    if (a != b && (a == 1 || a == 2 || b == 1 || b == 2)) return false;
                }
            }
        }
    }
    return true;
}

bool overlay_patch_apply_rect(uint8_t *fb, int fb_w, int fb_h, int bpp,
                              const overlay_patch_rect_t *r,
                              const uint8_t *blob, size_t blob_len)
{
    if (!fb || !blob || !r) return false;
    (void)fb_h;   /* geometry validated at parse */
    size_t row_bytes = (size_t)r->w * bpp / 8;
    if ((size_t)r->offset + row_bytes * (size_t)r->h > blob_len) return false;

    size_t fb_pitch = (size_t)fb_w * bpp / 8;
    const uint8_t *src = blob + r->offset;
    uint8_t *dst = fb + (size_t)r->y * fb_pitch + (size_t)r->x * bpp / 8;
    for (int row = 0; row < r->h; row++) {
        memcpy(dst, src, row_bytes);
        src += row_bytes;
        dst += fb_pitch;
    }
    return true;
}

void overlay_patch_include(overlay_patch_rect_t *window, int x, int y, int w, int h)
{
    if (!window->w) {
        *window = (overlay_patch_rect_t){ .x = x, .y = y, .w = w, .h = h };
        return;
    }
    int right = window->x + window->w, bottom = window->y + window->h;
    if (x < window->x) window->x = x;
    if (y < window->y) window->y = y;
    window->w = (right > x + w ? right : x + w) - window->x;
    window->h = (bottom > y + h ? bottom : y + h) - window->y;
}

bool overlay_patch_sync_4bpp(const overlay_patch_doc_t *doc, uint8_t *work,
                             const uint8_t *base, int width, int height,
                             overlay_patch_rect_t *window)
{
    if (!doc || !work || !base || !window || width <= 0 || width % 2 || height <= 0 ||
        doc->n_rects < 1 || doc->n_rects > OVERLAY_MAX_PATCH_RECTS)
        return false;

    /* A cumulative patch can repeat pixels from earlier updates to the
     * same frame. Compare against work, including any pending tap inversion.
     * Base already contains the final pixels even where rects overlap. */
    *window = (overlay_patch_rect_t){0};
    for (int i = 0; i < doc->n_rects; i++) {
        const overlay_patch_rect_t *r = &doc->rects[i];
        if (!patch_rect_ok(r, width, height, 4, doc->bytes)) return false;
        for (int y = r->y; y < r->y + r->h; y++) {
            size_t off = (size_t)y * (width / 2) + r->x / 2;
            int left = 0, right = r->w / 2;
            if (memcmp(work + off, base + off, right) == 0) continue;
            while (left < right && work[off + left] == base[off + left]) left++;
            while (right > left && work[off + right - 1] == base[off + right - 1]) right--;
            memcpy(work + off + left, base + off + left, right - left);
            overlay_patch_include(window, r->x + 2 * left, y, 2 * (right - left), 1);
        }
    }
    return true;
}

bool overlay_patch_rect_intersects(const overlay_patch_rect_t *r,
                                   int x, int y, int w, int h)
{
    return r->x < x + w && x < r->x + r->w &&
           r->y < y + h && y < r->y + r->h;
}
