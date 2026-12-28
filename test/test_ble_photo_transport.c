#include "ble_photo_transport.h"
#include <assert.h>
#include <stdio.h>

static bool parse(ble_photo_transport_t *transfer, const char *fields, bool extended_queue)
{
    cJSON *begin = cJSON_Parse(fields);
    assert(begin);
    bool valid = ble_photo_transport_parse(transfer, begin, 48000, extended_queue);
    cJSON_Delete(begin);
    return valid;
}

int main(void)
{
    ble_photo_transport_t t;
    assert(parse(&t, "{}", true));
    assert(t.wire_bytes == 48000 && t.ack_every == 1);
    assert(ble_photo_ack_due(&t, 0, 211));
    assert(parse(&t, "{\"encoding\":\"deflate-raw\",\"wire_bytes\":173}", false));
    assert(t.wire_bytes == 173 && t.ack_every == 1);
    assert(parse(&t, "{\"wwr_window\":16}", true));
    assert(t.wire_bytes == 48000 && t.ack_every == 4);
    assert(!parse(&t, "{\"wwr_window\":16}", false));
    assert(parse(&t, "{\"wwr_window\":16,\"encoding\":\"deflate-raw\",\"wire_bytes\":1251}", true));
    assert(t.wire_bytes == 1251 && t.ack_every == 4);
    for (size_t i = 0; i < 4; ++i)
        assert(ble_photo_ack_due(&t, 211 * i, 211 * (i + 1)) == (i == 3));
    assert(!ble_photo_ack_due(&t, 844, 1055));
    assert(ble_photo_ack_due(&t, 1055, 1055)); /* duplicate or gap */
    assert(!t.pending);
    assert(ble_photo_ack_due(&t, 1055, 1251)); /* short final group */
    assert(!t.pending);

    const char *invalid[] = {
        "{\"wwr_window\":4}", "{\"wwr_window\":16.1}", "{\"wwr_window\":\"16\"}",
        "{\"wwr_window\":null}", "{\"encoding\":\"deflate-raw\"}", "{\"wire_bytes\":123}",
        "{\"encoding\":\"gzip\",\"wire_bytes\":123}",
        "{\"encoding\":null,\"wire_bytes\":123}",
        "{\"encoding\":\"deflate-raw\",\"wire_bytes\":0}",
        "{\"encoding\":\"deflate-raw\",\"wire_bytes\":-1}",
        "{\"encoding\":\"deflate-raw\",\"wire_bytes\":1.5}",
        "{\"encoding\":\"deflate-raw\",\"wire_bytes\":\"123\"}",
        "{\"encoding\":\"deflate-raw\",\"wire_bytes\":48000}",
        "{\"encoding\":\"deflate-raw\",\"wire_bytes\":4294967297}",
    };
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i)
        assert(!parse(&t, invalid[i], true));
    puts("BLE photo transport negotiation, wire bounds and grouped ACKs PASS");
}
