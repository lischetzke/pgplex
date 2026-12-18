/* SPDX-License-Identifier: LGPL-3.0-only */
#include "test.h"
#include "common/jbuf.h"

int main(void)
{
    jbuf b;
    jb_init(&b);
    jb_json_str(&b, "a\"b\\c\n\x01\xc3\xa9\xff", -1);
    CHECK_STR(b.p, "\"a\\\"b\\\\c\\n\\u0001\xc3\xa9\\u00ff\"");
    jb_reset(&b);
    jb_putc(&b, '{');
    jb_kv_int(&b, "n", -5);
    jb_kv_str(&b, "s", "x");
    jb_putc(&b, '}');
    CHECK_STR(b.p, "{\"n\":-5,\"s\":\"x\"}");
    jb_free(&b);
    TEST_DONE();
}
