/* Runtime library (sql/pgplex_runtime.sql) against the real SQLite: install twice, overload
 * resolution, a differential table of SQLite vs. PostgreSQL expressions, a small benchmark.
 * Skips without PGPLEX_TEST_PG.
 * SPDX-License-Identifier: LGPL-3.0-only */
#include "test.h"

#include <libpq-fe.h>
#include <math.h>
#include <time.h>
#include <unistd.h>

#include "sqlite3.h"

extern const char pgplex_sql_pgplex_runtime[];


typedef struct {
    int type; /* SQLITE_INTEGER, SQLITE_FLOAT, SQLITE_TEXT, SQLITE_BLOB, SQLITE_NULL */
    long long i;
    double r;
    char *s; /* text or blob bytes (malloc'd) */
    int n;
} val;

typedef struct {
    const char *sq, *pg;
} tcase;

/* SQLite expression vs. the PostgreSQL expression the translator would emit. Where the runtime
 * contract returns text or double precision for something SQLite types differently, the SQLite side
 * carries the CAST; constants stand in for what the test SQLite lacks (ICU, Plex's collations,
 * levenshtein, editdist3). */
static const tcase cases[] = {
    /* truthiness */
    {"NOT NOT 1", "sqlite_truthy(1)"},
    {"NOT NOT 0", "sqlite_truthy(0)"},
    {"NOT NOT -1", "sqlite_truthy(-1)"},
    {"NOT NOT 5000000000", "sqlite_truthy(5000000000)"},
    {"NOT NOT 0.0", "sqlite_truthy(0.0)"},
    {"NOT NOT -0.0", "sqlite_truthy(-0.0::float8)"},
    {"NOT NOT 0.5", "sqlite_truthy(0.5)"},
    {"NOT NOT 1e-300", "sqlite_truthy(1e-300::float8)"},
    {"NOT NOT '1'", "sqlite_truthy('1')"},
    {"NOT NOT '0'", "sqlite_truthy('0')"},
    {"NOT NOT 'abc'", "sqlite_truthy('abc')"},
    {"NOT NOT ''", "sqlite_truthy('')"},
    {"NOT NOT '1abc'", "sqlite_truthy('1abc')"},
    {"NOT NOT '  12x'", "sqlite_truthy('  12x')"},
    {"NOT NOT '-0'", "sqlite_truthy('-0')"},
    {"NOT NOT '0x10'", "sqlite_truthy('0x10')"},
    {"NOT NOT '1e3'", "sqlite_truthy('1e3')"},
    {"NOT NOT '0e5'", "sqlite_truthy('0e5')"},
    {"NOT NOT '.5'", "sqlite_truthy('.5')"},
    {"NOT NOT '0.0001'", "sqlite_truthy('0.0001')"},
    {"NOT NOT '00.000'", "sqlite_truthy('00.000')"},
    {"NOT NOT '+3'", "sqlite_truthy('+3')"},
    {"NOT NOT ' -2'", "sqlite_truthy(' -2')"},
    {"NOT NOT '\t\n7'", "sqlite_truthy(E'\\t\\n7')"},
    {"NOT NOT '-'", "sqlite_truthy('-')"},
    {"NOT NOT '.'", "sqlite_truthy('.')"},
    {"NOT NOT 'e5'", "sqlite_truthy('e5')"},
    {"NOT NOT '0.0.5'", "sqlite_truthy('0.0.5')"},
    {"NOT NOT X'31'", "sqlite_truthy('\\x31'::bytea)"},
    {"NOT NOT X'30'", "sqlite_truthy('\\x30'::bytea)"},
    {"NOT NOT X''", "sqlite_truthy(''::bytea)"},
    {"NOT NOT NULL", "sqlite_truthy(NULL)"},
    {"NOT NOT TRUE", "sqlite_truthy(true)"},
    {"NOT NOT FALSE", "sqlite_truthy(false)"},
    {"NOT NOT CAST(NULL AS INTEGER)", "sqlite_truthy(NULL::bigint)"},
    /* typeof */
    {"typeof(1)", "sqlite_typeof(1)"},
    {"typeof(5000000000)", "sqlite_typeof(5000000000)"},
    {"typeof(1.5)", "sqlite_typeof(1.5)"},
    {"typeof('a')", "sqlite_typeof('a')"},
    {"typeof(X'00')", "sqlite_typeof('\\x00'::bytea)"},
    {"typeof(NULL)", "sqlite_typeof(NULL)"},
    {"typeof(TRUE)", "sqlite_typeof(true)"},
    {"typeof(CAST(NULL AS INTEGER))", "sqlite_typeof(NULL::bigint)"},
    {"typeof(1 = 1)", "sqlite_typeof(1 = 1)"},
    /* length */
    {"length('hello')", "sqlite_length('hello')"},
    {"length('h\xc3\xa9llo')", "sqlite_length('h\xc3\xa9llo')"},
    {"length('\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e')", "sqlite_length('\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e')"},
    {"length('\xf0\x9f\x98\x80x')", "sqlite_length('\xf0\x9f\x98\x80x')"},
    {"length('')", "sqlite_length('')"},
    {"length(NULL)", "sqlite_length(NULL)"},
    {"length(X'00ff00')", "sqlite_length('\\x00ff00'::bytea)"},
    {"length(12345)", "sqlite_length(12345)"},
    {"length(-42)", "sqlite_length(-42)"},
    {"length(-1.5)", "sqlite_length(-1.5)"},
    {"length(1e20)", "sqlite_length(1e20::float8)"},
    {"length(0.1)", "sqlite_length(0.1)"},
    {"length(1.0/3)", "sqlite_length(1.0::float8/3)"},
    {"length(100.0)", "sqlite_length(100.0)"},
    /* instr */
    {"instr('hello','l')", "sqlite_instr('hello','l')"},
    {"instr('hello','z')", "sqlite_instr('hello','z')"},
    {"instr('hello','')", "sqlite_instr('hello','')"},
    {"instr('','')", "sqlite_instr('','')"},
    {"instr('','a')", "sqlite_instr('','a')"},
    {"instr(NULL,'a')", "sqlite_instr(NULL,'a')"},
    {"instr('a',NULL)", "sqlite_instr('a',NULL)"},
    {"instr('h\xc3\xa9llo','l')", "sqlite_instr('h\xc3\xa9llo','l')"},
    {"instr('abcabc','cab')", "sqlite_instr('abcabc','cab')"},
    {"instr(X'010203',X'0203')", "sqlite_instr('\\x010203'::bytea,'\\x0203'::bytea)"},
    {"instr(X'010203',X'04')", "sqlite_instr('\\x010203'::bytea,'\\x04'::bytea)"},
    /* substr */
    {"substr('hello',2)", "sqlite_substr('hello',2)"},
    {"substr('hello',2,2)", "sqlite_substr('hello',2,2)"},
    {"substr('hello',0)", "sqlite_substr('hello',0)"},
    {"substr('hello',0,2)", "sqlite_substr('hello',0,2)"},
    {"substr('hello',0,0)", "sqlite_substr('hello',0,0)"},
    {"substr('hello',0,-1)", "sqlite_substr('hello',0,-1)"},
    {"substr('hello',-2)", "sqlite_substr('hello',-2)"},
    {"substr('hello',-2,1)", "sqlite_substr('hello',-2,1)"},
    {"substr('hello',-10,3)", "sqlite_substr('hello',-10,3)"},
    {"substr('hello',-5,2)", "sqlite_substr('hello',-5,2)"},
    {"substr('hello',-6,2)", "sqlite_substr('hello',-6,2)"},
    {"substr('hello',3,-2)", "sqlite_substr('hello',3,-2)"},
    {"substr('hello',-1,-2)", "sqlite_substr('hello',-1,-2)"},
    {"substr('hello',-3,-2)", "sqlite_substr('hello',-3,-2)"},
    {"substr('hello',2,-5)", "sqlite_substr('hello',2,-5)"},
    {"substr('hello',1,-1)", "sqlite_substr('hello',1,-1)"},
    {"substr('hello',10)", "sqlite_substr('hello',10)"},
    {"substr('hello',2,0)", "sqlite_substr('hello',2,0)"},
    {"substr('h\xc3\xa9llo',2,2)", "sqlite_substr('h\xc3\xa9llo',2,2)"},
    {"substr('h\xc3\xa9llo',-4)", "sqlite_substr('h\xc3\xa9llo',-4)"},
    {"substr(12345,2,3)", "sqlite_substr(12345,2,3)"},
    {"substr(-1.5,2)", "sqlite_substr(-1.5,2)"},
    {"substr(X'01020304',2,2)", "sqlite_substr('\\x01020304'::bytea,2,2)"},
    {"substr(X'01020304',-1)", "sqlite_substr('\\x01020304'::bytea,-1)"},
    {"substr(X'01020304',0,2)", "sqlite_substr('\\x01020304'::bytea,0,2)"},
    {"substr(NULL,1)", "sqlite_substr(NULL,1)"},
    {"substr('abc',NULL)", "sqlite_substr('abc',NULL)"},
    {"substr('abc',1,NULL)", "sqlite_substr('abc',1,NULL)"},
    /* round */
    {"round(2.5)", "sqlite_round(2.5)"},
    {"round(-2.5)", "sqlite_round(-2.5)"},
    {"round(0.5)", "sqlite_round(0.5)"},
    {"round(0.49999999999999994)", "sqlite_round(0.49999999999999994::float8)"},
    {"round(1.005,2)", "sqlite_round(1.005,2)"},
    {"round(2.675,2)", "sqlite_round(2.675,2)"},
    {"round(0.15,1)", "sqlite_round(0.15,1)"},
    {"round(1.45,1)", "sqlite_round(1.45,1)"},
    {"round(3.14159,3)", "sqlite_round(3.14159,3)"},
    {"round(-3.14159,4)", "sqlite_round(-3.14159,4)"},
    {"round(1234.5678,-1)", "sqlite_round(1234.5678,-1)"},
    {"round(5)", "sqlite_round(5)"},
    {"round(5,2)", "sqlite_round(5,2)"},
    {"round(NULL)", "sqlite_round(NULL)"},
    {"round(1.5,NULL)", "sqlite_round(1.5,NULL)"},
    {"round(1e20)", "sqlite_round(1e20::float8)"},
    {"round('2.5')", "sqlite_round('2.5')"},
    {"round(123456.789,40)", "sqlite_round(123456.789,40)"},
    /* hex / unhex */
    {"hex('abc')", "sqlite_hex('abc')"},
    {"hex('\xc3\xa9')", "sqlite_hex('\xc3\xa9')"},
    {"hex(X'00ff')", "sqlite_hex('\\x00ff'::bytea)"},
    {"hex(123)", "sqlite_hex(123)"},
    {"hex(1.5)", "sqlite_hex(1.5)"},
    {"hex(NULL)", "sqlite_hex(NULL)"},
    {"hex('')", "sqlite_hex('')"},
    {"unhex('616263')", "sqlite_unhex('616263')"},
    {"unhex('ABcd')", "sqlite_unhex('ABcd')"},
    {"unhex('6162z')", "sqlite_unhex('6162z')"},
    {"unhex('616')", "sqlite_unhex('616')"},
    {"unhex('')", "sqlite_unhex('')"},
    {"unhex(NULL)", "sqlite_unhex(NULL)"},
    {"unhex('61 62',' ')", "sqlite_unhex('61 62',' ')"},
    {"unhex('6 1',' ')", "sqlite_unhex('6 1',' ')"},
    {"unhex('61-62 63','- ')", "sqlite_unhex('61-62 63','- ')"},
    {"unhex('61 62','')", "sqlite_unhex('61 62','')"},
    /* char / unicode */
    {"char(72,105)", "sqlite_char(72,105)"},
    {"char(233)", "sqlite_char(233)"},
    {"char(128512)", "sqlite_char(128512)"},
    {"char(-1)", "sqlite_char(-1)"},
    {"char()", "sqlite_char()"},
    {"unicode('A')", "sqlite_unicode('A')"},
    {"unicode('\xc3\xa9t\xc3\xa9')", "sqlite_unicode('\xc3\xa9t\xc3\xa9')"},
    {"unicode('\xf0\x9f\x98\x80')", "sqlite_unicode('\xf0\x9f\x98\x80')"},
    {"unicode('')", "sqlite_unicode('')"},
    {"unicode(NULL)", "sqlite_unicode(NULL)"},
    /* printf / format (arguments in their SQLite text form) */
    {"printf('%d', 42)", "sqlite_printf('%d', sqlite_text(42))"},
    {"printf('%5d|', 42)", "sqlite_printf('%5d|', sqlite_text(42))"},
    {"printf('%-5d|', 42)", "sqlite_printf('%-5d|', sqlite_text(42))"},
    {"printf('%05d', -42)", "sqlite_printf('%05d', sqlite_text(-42))"},
    {"printf('%+d % d', 5, 5)", "sqlite_printf('%+d % d', sqlite_text(5), sqlite_text(5))"},
    {"printf('%,d', -1234567)", "sqlite_printf('%,d', sqlite_text(-1234567))"},
    {"printf('%.5d', 42)", "sqlite_printf('%.5d', sqlite_text(42))"},
    {"printf('%x %X %o', 255, 255, 8)", "sqlite_printf('%x %X %o', sqlite_text(255), sqlite_text(255), sqlite_text(8))"},
    {"printf('%#x %#o', 255, 8)", "sqlite_printf('%#x %#o', sqlite_text(255), sqlite_text(8))"},
    {"printf('%x', -1)", "sqlite_printf('%x', sqlite_text(-1))"},
    {"printf('%u', -1)", "sqlite_printf('%u', sqlite_text(-1))"},
    {"printf('%d', '12abc')", "sqlite_printf('%d', '12abc')"},
    {"printf('%d', 3.9)", "sqlite_printf('%d', sqlite_text(3.9))"},
    {"printf('%d')", "sqlite_printf('%d')"},
    {"printf('%s|%10s|%-10s|', 'ab', 'cd', 'ef')", "sqlite_printf('%s|%10s|%-10s|', 'ab', 'cd', 'ef')"},
    {"printf('%.2s', 'abcdef')", "sqlite_printf('%.2s', 'abcdef')"},
    {"printf('%s', NULL)", "sqlite_printf('%s', NULL)"},
    {"printf('%s %s', 12, 1.5)", "sqlite_printf('%s %s', sqlite_text(12), sqlite_text(1.5))"},
    {"printf('%q', 'it''s')", "sqlite_printf('%q', 'it''s')"},
    {"printf('%Q', 'it''s')", "sqlite_printf('%Q', 'it''s')"},
    {"printf('%Q', NULL)", "sqlite_printf('%Q', NULL)"},
    {"printf('%q', NULL)", "sqlite_printf('%q', NULL)"},
    {"printf('%w', 'a\"b')", "sqlite_printf('%w', 'a\"b')"},
    {"printf('%c%c', 'xyz', 65)", "sqlite_printf('%c%c', 'xyz', sqlite_text(65))"},
    {"printf('%5c|%.3c', 'x', 'y')", "sqlite_printf('%5c|%.3c', 'x', 'y')"},
    {"printf('100%%')", "sqlite_printf('100%%')"},
    {"printf('%f', 3.14159)", "sqlite_printf('%f', sqlite_text(3.14159))"},
    {"printf('%.3f', 2.0005)", "sqlite_printf('%.3f', sqlite_text(2.0005))"},
    {"printf('%10.2f|', -3.14159)", "sqlite_printf('%10.2f|', sqlite_text(-3.14159))"},
    {"printf('%-10.2f|', 3.14159)", "sqlite_printf('%-10.2f|', sqlite_text(3.14159))"},
    {"printf('%010.2f', -3.14159)", "sqlite_printf('%010.2f', sqlite_text(-3.14159))"},
    {"printf('%.0f %.0f %.0f', 0.5, 1.5, 2.5)", "sqlite_printf('%.0f %.0f %.0f', sqlite_text(0.5), sqlite_text(1.5), sqlite_text(2.5))"},
    {"printf('%#.0f', 3.0)", "sqlite_printf('%#.0f', sqlite_text(3.0))"},
    {"printf('%,.2f', 1234567.891)", "sqlite_printf('%,.2f', sqlite_text(1234567.891))"},
    {"printf('%e', 12345.678)", "sqlite_printf('%e', sqlite_text(12345.678))"},
    {"printf('%.3E', 0.000123456)", "sqlite_printf('%.3E', sqlite_text(0.000123456))"},
    {"printf('%g %g %g', 100000, 1000000, 0.0001)", "sqlite_printf('%g %g %g', sqlite_text(100000), sqlite_text(1000000), sqlite_text(0.0001))"},
    {"printf('%g %G', 0.00001234, 1e-10)", "sqlite_printf('%g %G', sqlite_text(0.00001234), sqlite_text(1e-10::float8))"},
    {"printf('%#g', 1.5)", "sqlite_printf('%#g', sqlite_text(1.5))"},
    {"printf('%!.15g', 0.1)", "sqlite_printf('%!.15g', sqlite_text(0.1))"},
    {"printf('%.15g', 1.0/3)", "sqlite_printf('%.15g', sqlite_text(1.0::float8/3))"},
    {"printf('%f', 'abc')", "sqlite_printf('%f', 'abc')"},
    {"printf('%.3e|%e', 1.5e300, -2.5e-300)", "sqlite_printf('%.3e|%e', sqlite_text(1.5e300::float8), sqlite_text(-2.5e-300::float8))"},
    {"printf('%*d|%-*d|', 4, 1, 4, 2)", "sqlite_printf('%*d|%-*d|', '4', '1', '4', '2')"},
    {"printf('%.*f', 2, 3.14159)", "sqlite_printf('%.*f', '2', sqlite_text(3.14159))"},
    {"printf('%r %r %r %r', 1, 2, 3, 11)", "sqlite_printf('%r %r %r %r', '1', '2', '3', '11')"},
    {"printf('ab%yc')", "sqlite_printf('ab%yc')"},
    {"printf('ab%')", "sqlite_printf('ab%')"},
    {"printf(NULL, 1)", "sqlite_printf(NULL, '1')"},
    {"format('%s-%d', 'x', 7)", "sqlite_format('%s-%d', 'x', sqlite_text(7))"},
    /* REAL arguments in sqlite_text() form: '1.0e+20', 'Inf' */
    {"printf('%d|%d', 1e15, 1e20)", "sqlite_printf('%d|%d', sqlite_text(1e15::float8), sqlite_text(1e20::float8))"},
    {"printf('%d|%d|%x', -1e20, 2.5e17, 1e16)", "sqlite_printf('%d|%d|%x', sqlite_text(-1e20::float8), sqlite_text(2.5e17::float8), sqlite_text(1e16::float8))"},
    {"printf('%d|%d', 1e400, -1e400)", "sqlite_printf('%d|%d', sqlite_text('Infinity'::float8), sqlite_text('-Infinity'::float8))"},
    {"printf('%f|%e|%g|%5.1f', 1e400, -1e400, 1e400, -1e400)", "sqlite_printf('%f|%e|%g|%5.1f', sqlite_text('Infinity'::float8), sqlite_text('-Infinity'::float8), sqlite_text('Infinity'::float8), sqlite_text('-Infinity'::float8))"},
    /* real -> text (CAST AS TEXT) */
    {"CAST(0.1 AS TEXT)", "sqlite_text(0.1::float8)"},
    {"CAST(1.0/3 AS TEXT)", "sqlite_text(1.0::float8/3)"},
    {"CAST(2.0/3 AS TEXT)", "sqlite_text(2.0::float8/3)"},
    {"CAST(1e20 AS TEXT)", "sqlite_text(1e20::float8)"},
    {"CAST(1e16 AS TEXT)", "sqlite_text(1e16::float8)"},
    {"CAST(123456789012345678 AS REAL) || ''", "sqlite_text(123456789012345678::float8)"},
    {"CAST(1.5e-7 AS TEXT)", "sqlite_text(1.5e-7::float8)"},
    {"CAST(0.0001 AS TEXT)", "sqlite_text(0.0001::float8)"},
    {"CAST(-0.0 AS TEXT)", "sqlite_text(-0.0::float8)"},
    {"CAST(49.47 AS TEXT)", "sqlite_text(49.47::float8)"},
    {"CAST(0.1+0.2 AS TEXT)", "sqlite_text(0.1::float8+0.2::float8)"},
    {"CAST(1e400 AS TEXT)", "sqlite_text('Infinity'::float8)"},
    {"CAST(-1e400 AS TEXT)", "sqlite_text('-Infinity'::float8)"},
    {"CAST(5e-324 AS TEXT)", "sqlite_text(5e-324::float8)"},
    {"CAST(1.7976931348623157e308 AS TEXT)", "sqlite_text(1.7976931348623157e308::float8)"},
    /* scalar max / min */
    {"max(1,2,3)", "sqlite_max(1,2,3)"},
    {"max(1,NULL,3)", "sqlite_max(1,NULL,3)"},
    {"min(NULL,1)", "sqlite_min(NULL,1)"},
    {"max(1,2.5)", "sqlite_max(1,2.5)"},
    {"max(3,2.5)", "sqlite_max(3,2.5)"},
    {"min(-1.5,-2)", "sqlite_min(-1.5,-2)"},
    {"min('a','B')", "sqlite_min('a','B')"},
    {"max('abc','abd','ab')", "sqlite_max('abc','abd','ab')"},
    {"max('\xc3\xa9','z')", "sqlite_max('\xc3\xa9','z')"},
    /* aggregates */
    {"(SELECT group_concat(column1) FROM (VALUES (1),(NULL),(3)) v)", "(SELECT sqlite_group_concat(column1) FROM (VALUES (1),(NULL),(3)) v)"},
    {"(SELECT group_concat(column1, '; ') FROM (VALUES ('a'),('b'),(NULL),('c')) v)", "(SELECT sqlite_group_concat(column1, '; ') FROM (VALUES ('a'),('b'),(NULL),('c')) v)"},
    {"(SELECT group_concat(column1) FROM (VALUES (NULL),(NULL)) v)", "(SELECT sqlite_group_concat(column1) FROM (VALUES (NULL),(NULL)) v)"},
    {"(SELECT group_concat(column1) FROM (VALUES (1.5),(2.0),(0.1)) v)", "(SELECT sqlite_group_concat(column1) FROM (VALUES (1.5::float8),(2.0),(0.1)) v)"},
    {"(SELECT group_concat(column1) FROM (VALUES (''),('a'),('')) v)", "(SELECT sqlite_group_concat(column1) FROM (VALUES (''),('a'),('')) v)"},
    {"(SELECT group_concat(column1, NULL) FROM (VALUES ('a'),('b')) v)", "(SELECT sqlite_group_concat(column1, NULL) FROM (VALUES ('a'),('b')) v)"},
    {"(SELECT group_concat(column1, '') FROM (VALUES ('a'),('b')) v)", "(SELECT sqlite_group_concat(column1, '') FROM (VALUES ('a'),('b')) v)"},
    {"(SELECT group_concat(column1) FROM (VALUES (X'6162'),(X'63')) v)", "(SELECT sqlite_group_concat(column1) FROM (VALUES ('\\x6162'::bytea),('\\x63')) v)"},
    {"(SELECT group_concat(column1) FROM (VALUES (1)) v WHERE 0)", "(SELECT sqlite_group_concat(column1) FROM (VALUES (1)) v WHERE false)"},
    {"(SELECT total(column1) FROM (VALUES (1),(2),(NULL)) v)", "(SELECT sqlite_total(column1) FROM (VALUES (1),(2),(NULL)) v)"},
    {"(SELECT total(column1) FROM (VALUES (1)) v WHERE 0)", "(SELECT sqlite_total(column1) FROM (VALUES (1)) v WHERE false)"},
    {"(SELECT total(column1) FROM (VALUES (1.5),(2.25)) v)", "(SELECT sqlite_total(column1) FROM (VALUES (1.5::float8),(2.25)) v)"},
    {"(SELECT total(column1) FROM (VALUES ('1.5'),('x'),('2abc')) v)", "(SELECT sqlite_total(column1) FROM (VALUES ('1.5'),('x'),('2abc')) v)"},
    {"(SELECT total(column1) FROM (VALUES (5000000000),(5000000000)) v)", "(SELECT sqlite_total(column1) FROM (VALUES (5000000000),(5000000000)) v)"},
    /* any_value() is not in this SQLite build */
    {"7", "(SELECT sqlite_any_value(column1) FROM (VALUES (7),(7)) v)"},
    {"'x'", "(SELECT sqlite_any_value(column1) FROM (VALUES (NULL),('x')) v)"},
    {"NULL", "(SELECT sqlite_any_value(column1) FROM (VALUES (NULL::int)) v)"},
    /* division and remainder */
    {"7/2", "sqlite_div(7,2)"},
    {"-7/2", "sqlite_div(-7,2)"},
    {"7/-2", "sqlite_div(7,-2)"},
    {"7/0", "sqlite_div(7,0)"},
    {"0/5", "sqlite_div(0,5)"},
    {"7.0/2", "sqlite_div(7.0,2)"},
    {"7/2.0", "sqlite_div(7,2.0)"},
    {"7/2.5", "sqlite_div(7,2.5)"},
    {"7.5/0.0", "sqlite_div(7.5,0.0)"},
    {"5/-0.0", "sqlite_div(5,-0.0::float8)"},
    {"9223372036854775807/2", "sqlite_div(9223372036854775807,2)"},
    {"NULL/2", "sqlite_div(NULL,2)"},
    {"7/NULL", "sqlite_div(7,NULL)"},
    {"CAST(7 AS INTEGER)/CAST(2 AS INTEGER)", "sqlite_div(7::bigint,2::bigint)"},
    {"CAST('7'/'2' AS REAL)", "sqlite_div('7','2')"},
    {"CAST('7.5'/2 AS REAL)", "sqlite_div('7.5',2)"},
    {"CAST('abc'/2 AS REAL)", "sqlite_div('abc',2)"},
    {"CAST(5/'abc' AS REAL)", "sqlite_div(5,'abc')"},
    {"CAST('12abc'/5 AS REAL)", "sqlite_div('12abc',5)"},
    {"CAST('1e1'/4 AS REAL)", "sqlite_div('1e1',4)"},
    {"CAST(9/'2' AS REAL)", "sqlite_div(9::bigint,'2')"},
    {"7%3", "sqlite_mod(7,3)"},
    {"-7%3", "sqlite_mod(-7,3)"},
    {"7%-3", "sqlite_mod(7,-3)"},
    {"7%0", "sqlite_mod(7,0)"},
    {"7%-1", "sqlite_mod(7,-1)"},
    {"7.5%2", "sqlite_mod(7.5,2)"},
    {"-7.5%2", "sqlite_mod(-7.5,2)"},
    {"7%2.5", "sqlite_mod(7,2.5)"},
    {"7%0.5", "sqlite_mod(7,0.5)"},
    {"7.9%2.9", "sqlite_mod(7.9,2.9)"},
    {"CAST('7'%'3' AS REAL)", "sqlite_mod('7','3')"},
    {"CAST('7'%0 AS REAL)", "sqlite_mod('7',0)"},
    {"CAST('-7.5x'%2 AS REAL)", "sqlite_mod('-7.5x',2)"},
    {"7.5%'2'", "sqlite_mod(7.5,'2')"},
    /* CAST */
    {"CAST('12abc' AS INTEGER)", "sqlite_cast_int('12abc')"},
    {"CAST('  -3.7xyz' AS INTEGER)", "sqlite_cast_int('  -3.7xyz')"},
    {"CAST('1e3' AS INTEGER)", "sqlite_cast_int('1e3')"},
    {"CAST('0x10' AS INTEGER)", "sqlite_cast_int('0x10')"},
    {"CAST('abc' AS INTEGER)", "sqlite_cast_int('abc')"},
    {"CAST('' AS INTEGER)", "sqlite_cast_int('')"},
    {"CAST('+007' AS INTEGER)", "sqlite_cast_int('+007')"},
    {"CAST('-0' AS INTEGER)", "sqlite_cast_int('-0')"},
    {"CAST(3.99 AS INTEGER)", "sqlite_cast_int(3.99)"},
    {"CAST(-3.99 AS INTEGER)", "sqlite_cast_int(-3.99)"},
    {"CAST(1e30 AS INTEGER)", "sqlite_cast_int(1e30::float8)"},
    {"CAST(-1e30 AS INTEGER)", "sqlite_cast_int(-1e30::float8)"},
    {"CAST('99999999999999999999' AS INTEGER)", "sqlite_cast_int('99999999999999999999')"},
    {"CAST('-99999999999999999999' AS INTEGER)", "sqlite_cast_int('-99999999999999999999')"},
    {"CAST('9223372036854775808' AS INTEGER)", "sqlite_cast_int('9223372036854775808')"},
    {"CAST('-9223372036854775808' AS INTEGER)", "sqlite_cast_int('-9223372036854775808')"},
    {"CAST(X'3132' AS INTEGER)", "sqlite_cast_int('\\x3132'::bytea)"},
    {"CAST(NULL AS INTEGER)", "sqlite_cast_int(NULL)"},
    {"CAST(TRUE AS INTEGER)", "sqlite_cast_int(true)"},
    {"CAST(' 1.5e2x' AS REAL)", "sqlite_cast_real(' 1.5e2x')"},
    {"CAST('abc' AS REAL)", "sqlite_cast_real('abc')"},
    {"CAST('.5' AS REAL)", "sqlite_cast_real('.5')"},
    {"CAST('5.' AS REAL)", "sqlite_cast_real('5.')"},
    {"CAST('-' AS REAL)", "sqlite_cast_real('-')"},
    {"CAST('1e' AS REAL)", "sqlite_cast_real('1e')"},
    {"CAST('1e400' AS REAL)", "sqlite_cast_real('1e400')"},
    {"CAST('-1e400' AS REAL)", "sqlite_cast_real('-1e400')"},
    {"CAST('1e-400' AS REAL)", "sqlite_cast_real('1e-400')"},
    {"CAST('1.7976931348623159e308' AS REAL)", "sqlite_cast_real('1.7976931348623159e308')"},
    {"CAST('0x1A' AS REAL)", "sqlite_cast_real('0x1A')"},
    {"CAST(5 AS REAL)", "sqlite_cast_real(5)"},
    {"CAST(X'2E35' AS REAL)", "sqlite_cast_real('\\x2e35'::bytea)"},
    {"CAST(CAST('12abc' AS NUMERIC) AS REAL)", "sqlite_cast_numeric('12abc')"},
    {"CAST(CAST('1.5' AS NUMERIC) AS REAL)", "sqlite_cast_numeric('1.5')"},
    {"CAST(CAST('abc' AS NUMERIC) AS REAL)", "sqlite_cast_numeric('abc')"},
    {"CAST(CAST(' 1e2 ' AS NUMERIC) AS REAL)", "sqlite_cast_numeric(' 1e2 ')"},
    {"CAST(CAST(7 AS NUMERIC) AS REAL)", "sqlite_cast_numeric(7)"},
    {"CAST('abc' AS BLOB)", "sqlite_cast_blob('abc')"},
    {"CAST('\xc3\xa9' AS BLOB)", "sqlite_cast_blob('\xc3\xa9')"},
    {"CAST(123 AS BLOB)", "sqlite_cast_blob(123)"},
    {"CAST(1.5 AS BLOB)", "sqlite_cast_blob(1.5)"},
    {"CAST(X'00' AS BLOB)", "sqlite_cast_blob('\\x00'::bytea)"},
    {"CAST(NULL AS BLOB)", "sqlite_cast_blob(NULL)"},
    /* GLOB (value GLOB pattern = sqlite_glob(pattern, value)) */
    {"'abc' GLOB 'a*'", "sqlite_glob('a*','abc')"},
    {"'abc' GLOB 'A*'", "sqlite_glob('A*','abc')"},
    {"'abc' GLOB 'a?c'", "sqlite_glob('a?c','abc')"},
    {"'ac' GLOB 'a?c'", "sqlite_glob('a?c','ac')"},
    {"'' GLOB '*'", "sqlite_glob('*','')"},
    {"'bx' GLOB '[abc]x'", "sqlite_glob('[abc]x','bx')"},
    {"'dx' GLOB '[abc]x'", "sqlite_glob('[abc]x','dx')"},
    {"'dx' GLOB '[^abc]x'", "sqlite_glob('[^abc]x','dx')"},
    {"'b' GLOB '[a-c]'", "sqlite_glob('[a-c]','b')"},
    {"'b' GLOB '[c-a]'", "sqlite_glob('[c-a]','b')"},
    {"']' GLOB '[]]'", "sqlite_glob('[]]',']')"},
    {"'x' GLOB '[^]]'", "sqlite_glob('[^]]','x')"},
    {"'-' GLOB '[a-]'", "sqlite_glob('[a-]','-')"},
    {"'-' GLOB '[-a]'", "sqlite_glob('[-a]','-')"},
    {"'a[' GLOB 'a['", "sqlite_glob('a[','a[')"},
    {"'file42.txt' GLOB '*[0-9]*'", "sqlite_glob('*[0-9]*','file42.txt')"},
    {"'abc' GLOB 'a.c'", "sqlite_glob('a.c','abc')"},
    {"'a.c' GLOB 'a.c'", "sqlite_glob('a.c','a.c')"},
    {"'a*b' GLOB 'a[*]b'", "sqlite_glob('a[*]b','a*b')"},
    {"'a\\b' GLOB 'a\\b'", "sqlite_glob('a\\b','a\\b')"},
    {"'\xc3\xa9t\xc3\xa9' GLOB '?t?'", "sqlite_glob('?t?','\xc3\xa9t\xc3\xa9')"},
    {"'(x)' GLOB '(*)'", "sqlite_glob('(*)','(x)')"},
    {"NULL GLOB 'a'", "sqlite_glob('a',NULL)"},
    /* LIKE: ASCII case folding only */
    {"'abc' LIKE 'A%'", "sqlite_like('A%','abc')"},
    {"'ABC' LIKE 'a_c'", "sqlite_like('a_c','ABC')"},
    {"'Z' LIKE 'z'", "sqlite_like('z','Z')"},
    {"'\xc3\xa9' LIKE '\xc3\x89'", "sqlite_like('\xc3\x89','\xc3\xa9')"},
    {"'abc' LIKE '%'", "sqlite_like('%','abc')"},
    {"'' LIKE '%'", "sqlite_like('%','')"},
    {"'abc' LIKE 'ab'", "sqlite_like('ab','abc')"},
    {"'a.c' LIKE 'a.c'", "sqlite_like('a.c','a.c')"},
    {"'abc' LIKE 'a.c'", "sqlite_like('a.c','abc')"},
    {"'a[b' LIKE 'a[b'", "sqlite_like('a[b','a[b')"},
    {"'line1\nline2' LIKE 'line1%2'", "sqlite_like('line1%2',E'line1\\nline2')"},
    {"'10%' LIKE '10\\%' ESCAPE '\\'", "sqlite_like('10\\%','10%','\\')"},
    {"'105' LIKE '10\\%' ESCAPE '\\'", "sqlite_like('10\\%','105','\\')"},
    {"'a%b' LIKE 'a!%b' ESCAPE '!'", "sqlite_like('a!%b','a%b','!')"},
    {"'a_c' LIKE 'a\\_c' ESCAPE '\\'", "sqlite_like('a\\_c','a_c','\\')"},
    {"'abc' LIKE 'abc\\' ESCAPE '\\'", "sqlite_like('abc\\','abc','\\')"},
    {"'a%c' LIKE 'a%c' ESCAPE '%'", "sqlite_like('a%c','a%c','%')"},
    {"'abc' LIKE 'a%c' ESCAPE '%'", "sqlite_like('a%c','abc','%')"},
    {"'x' LIKE NULL", "sqlite_like(NULL,'x')"},
    {"'x' LIKE 'x' ESCAPE NULL", "sqlite_like('x','x',NULL)"},
    /* date and time; fixed values only */
    {"date('2024-02-29 13:45:30.123')", "sqlite_date('2024-02-29 13:45:30.123')"},
    {"time('2024-02-29 13:45:30.123')", "sqlite_time('2024-02-29 13:45:30.123')"},
    {"datetime('2024-02-29 13:45:30.123')", "sqlite_datetime('2024-02-29 13:45:30.123')"},
    {"julianday('2024-02-29 13:45:30.123')", "sqlite_julianday('2024-02-29 13:45:30.123')"},
    {"unixepoch('2024-02-29 13:45:30.123')", "sqlite_unixepoch('2024-02-29 13:45:30.123')"},
    {"strftime('%Y-%m-%d %H:%M:%S', '2024-02-29 13:45:30.123')", "sqlite_strftime('%Y-%m-%d %H:%M:%S', '2024-02-29 13:45:30.123')"},
    {"strftime('%f|%j|%J|%s|%w|%u', '2024-02-29 13:45:30.123')", "sqlite_strftime('%f|%j|%J|%s|%w|%u', '2024-02-29 13:45:30.123')"},
    {"strftime('%W|%U|%V|%G|%g', '2024-12-30')", "sqlite_strftime('%W|%U|%V|%G|%g', '2024-12-30')"},
    {"strftime('%W|%U|%V|%G|%g', '2021-01-01')", "sqlite_strftime('%W|%U|%V|%G|%g', '2021-01-01')"},
    {"strftime('%e|%k|%l|%I|%p|%P', '2024-03-05 00:07:00')", "sqlite_strftime('%e|%k|%l|%I|%p|%P', '2024-03-05 00:07:00')"},
    {"strftime('%l|%I|%p|%R|%T|%F|%%', '2024-03-05 15:07:09')", "sqlite_strftime('%l|%I|%p|%R|%T|%F|%%', '2024-03-05 15:07:09')"},
    {"strftime('%Q', '2024-03-05')", "sqlite_strftime('%Q', '2024-03-05')"},
    /* years below 1000 and BC: C's %04d / %02d, not a cut */
    {"strftime('%Y|%F|%G|%g', 0)", "sqlite_strftime('%Y|%F|%G|%g', 0)"},
    {"strftime('%Y|%F|%G|%g', 86400)", "sqlite_strftime('%Y|%F|%G|%g', 86400)"},
    {"strftime('%Y|%F|%G|%g', '-0044-03-15')", "sqlite_strftime('%Y|%F|%G|%g', '-0044-03-15')"},
    {"strftime('%Y|%F|%G|%g', '0000-01-01')", "sqlite_strftime('%Y|%F|%G|%g', '0000-01-01')"},
    {"strftime('%Y|%F|%G|%g', '0099-06-01')", "sqlite_strftime('%Y|%F|%G|%g', '0099-06-01')"},
    {"date(0) || ' ' || datetime(86400)", "sqlite_date(0) || ' ' || sqlite_datetime(86400)"},
    {"strftime('%s', '2024-01-01 00:00:00', 'utc')", "sqlite_strftime('%s', '2024-01-01 00:00:00', 'utc')"},
    {"strftime('%s', 1700000000, 'utc')", "sqlite_strftime('%s', 1700000000, 'utc')"},
    {"strftime('%s', '1700000000', 'unixepoch')", "sqlite_strftime('%s', '1700000000', 'unixepoch')"},
    {"datetime(1700000000, 'unixepoch')", "sqlite_datetime(1700000000, 'unixepoch')"},
    {"datetime(1700000000.5, 'unixepoch', 'subsec')", "sqlite_datetime(1700000000.5, 'unixepoch', 'subsec')"},
    {"datetime(1700000000, 'auto')", "sqlite_datetime(1700000000, 'auto')"},
    {"datetime(2460000.25, 'auto')", "sqlite_datetime(2460000.25, 'auto')"},
    {"datetime(1700000000, 'start of day', 'unixepoch')", "sqlite_datetime(1700000000, 'start of day', 'unixepoch')"},
    {"date(2460000.5)", "sqlite_date(2460000.5)"},
    {"datetime(2451545.0)", "sqlite_datetime(2451545.0)"},
    {"datetime('2451545.0')", "sqlite_datetime('2451545.0')"},
    {"datetime(2451545, 'julianday')", "sqlite_datetime(2451545, 'julianday')"},
    {"datetime('2024-01-31', '+1 month')", "sqlite_datetime('2024-01-31', '+1 month')"},
    {"datetime('2024-01-31', '+1 month', 'floor')", "sqlite_datetime('2024-01-31', '+1 month', 'floor')"},
    {"datetime('2024-03-31', '-1 month')", "sqlite_datetime('2024-03-31', '-1 month')"},
    {"date('2024-02-29', '+1 year')", "sqlite_date('2024-02-29', '+1 year')"},
    {"date('2024-05-15', '+12 months', '-13 months')", "sqlite_date('2024-05-15', '+12 months', '-13 months')"},
    {"datetime('2024-01-01', '+1.5 months')", "sqlite_datetime('2024-01-01', '+1.5 months')"},
    {"datetime('2024-01-01 10:00:00', '+1 day', '-3 hours', '+90 minutes', '+30 seconds')", "sqlite_datetime('2024-01-01 10:00:00', '+1 day', '-3 hours', '+90 minutes', '+30 seconds')"},
    {"datetime('2024-01-01 10:00:00', '+1.5 days')", "sqlite_datetime('2024-01-01 10:00:00', '+1.5 days')"},
    {"datetime('2024-01-01 10:00:00', '-0.25 hours')", "sqlite_datetime('2024-01-01 10:00:00', '-0.25 hours')"},
    {"datetime('2024-01-01 10:00:00', '+01:30')", "sqlite_datetime('2024-01-01 10:00:00', '+01:30')"},
    {"datetime('2024-01-01 10:00:00', '-00:15:30')", "sqlite_datetime('2024-01-01 10:00:00', '-00:15:30')"},
    {"datetime('2024-01-31 10:00:00', '+0001-01-02')", "sqlite_datetime('2024-01-31 10:00:00', '+0001-01-02')"},
    {"datetime('2024-01-31 10:00:00', '-0000-02-00 01:00')", "sqlite_datetime('2024-01-31 10:00:00', '-0000-02-00 01:00')"},
    {"datetime('2024-05-17 13:14:15', 'start of day')", "sqlite_datetime('2024-05-17 13:14:15', 'start of day')"},
    {"datetime('2024-05-17 13:14:15', 'start of month')", "sqlite_datetime('2024-05-17 13:14:15', 'start of month')"},
    {"datetime('2024-05-17 13:14:15', 'start of year')", "sqlite_datetime('2024-05-17 13:14:15', 'start of year')"},
    {"date('2024-02-10', 'start of month', '+1 month', '-1 day')", "sqlite_date('2024-02-10', 'start of month', '+1 month', '-1 day')"},
    {"date('2024-05-17', 'weekday 0')", "sqlite_date('2024-05-17', 'weekday 0')"},
    {"date('2024-05-17', 'weekday 5')", "sqlite_date('2024-05-17', 'weekday 5')"},
    {"date('2024-05-17', 'weekday 3')", "sqlite_date('2024-05-17', 'weekday 3')"},
    {"date('2024-05-17', 'weekday 7')", "sqlite_date('2024-05-17', 'weekday 7')"},
    {"datetime('2024-05-17 13:14:15', 'utc')", "sqlite_datetime('2024-05-17 13:14:15', 'utc')"},
    {"datetime('2024-05-17 13:14:15', 'localtime')", "sqlite_datetime('2024-05-17 13:14:15', 'localtime')"},
    {"datetime('2024-05-17 13:14:15.678', 'subsec')", "sqlite_datetime('2024-05-17 13:14:15.678', 'subsec')"},
    {"time('13:14:15.678', 'subsecond')", "sqlite_time('13:14:15.678', 'subsecond')"},
    {"unixepoch('2024-05-17 13:14:15', 'ceiling')", "sqlite_unixepoch('2024-05-17 13:14:15', 'ceiling')"},
    {"datetime('2024-05-17', 'bogus')", "sqlite_datetime('2024-05-17', 'bogus')"},
    {"datetime('2024-05-17', NULL)", "sqlite_datetime('2024-05-17', NULL)"},
    {"time('12:34')", "sqlite_time('12:34')"},
    {"time('12:34:56.789')", "sqlite_time('12:34:56.789')"},
    {"datetime('12:34:56')", "sqlite_datetime('12:34:56')"},
    {"datetime('2024-01-01T10:00:00Z')", "sqlite_datetime('2024-01-01T10:00:00Z')"},
    {"datetime('2024-01-01 10:00:00+02:00')", "sqlite_datetime('2024-01-01 10:00:00+02:00')"},
    {"datetime('2024-01-01 10:00:00 -05:30')", "sqlite_datetime('2024-01-01 10:00:00 -05:30')"},
    {"datetime('2024-01-01 10:00')", "sqlite_datetime('2024-01-01 10:00')"},
    {"date('2023-02-30')", "sqlite_date('2023-02-30')"},
    {"date('2023-02-30', '+0 days')", "sqlite_date('2023-02-30', '+0 days')"},
    {"date('2023-13-01')", "sqlite_date('2023-13-01')"},
    {"date('2023-1-01')", "sqlite_date('2023-1-01')"},
    {"date('garbage')", "sqlite_date('garbage')"},
    {"date(NULL)", "sqlite_date(NULL)"},
    {"datetime('2024-01-01 24:00:00')", "sqlite_datetime('2024-01-01 24:00:00')"},
    {"datetime('2024-01-01 10:60:00')", "sqlite_datetime('2024-01-01 10:60:00')"},
    {"datetime('-0010-06-01 00:00:00')", "sqlite_datetime('-0010-06-01 00:00:00')"},
    {"julianday('2000-01-01 12:00:00')", "sqlite_julianday('2000-01-01 12:00:00')"},
    {"julianday(2451545.25)", "sqlite_julianday(2451545.25)"},
    {"unixepoch('1970-01-01')", "sqlite_unixepoch('1970-01-01')"},
    {"unixepoch('1969-12-31 23:59:59')", "sqlite_unixepoch('1969-12-31 23:59:59')"},
    {"strftime('%Y', 'NOW') > '2000'", "sqlite_strftime('%Y', 'NOW') > '2000'"},
    {"length(datetime('now')) = 19", "length(sqlite_datetime('now')) = 19"},
    {"length(date()) = 10", "length(sqlite_date()) = 10"},
    /* JSON (json_extract and ->> as text, per the runtime contract) */
    {"CAST(json_extract('{\"a\":1}', '$.a') AS TEXT)", "sqlite_json_extract('{\"a\":1}', '$.a')"},
    {"CAST(json_extract('{\"b\":\"x\\\"y\"}', '$.b') AS TEXT)", "sqlite_json_extract('{\"b\":\"x\\\"y\"}', '$.b')"},
    {"CAST(json_extract('{\"c\":1.50}', '$.c') AS TEXT)", "sqlite_json_extract('{\"c\":1.50}', '$.c')"},
    {"CAST(json_extract('{\"c\":1e2}', '$.c') AS TEXT)", "sqlite_json_extract('{\"c\":1e2}', '$.c')"},
    {"CAST(json_extract('{\"c\":-0}', '$.c') AS TEXT)", "sqlite_json_extract('{\"c\":-0}', '$.c')"},
    {"CAST(json_extract('{\"c\":12345678901234567890}', '$.c') AS TEXT)", "sqlite_json_extract('{\"c\":12345678901234567890}', '$.c')"},
    {"CAST(json_extract('{\"c\":1e400}', '$.c') AS TEXT)", "sqlite_json_extract('{\"c\":1e400}', '$.c')"},
    {"CAST(json_extract('{\"c\":-1e-400}', '$.c') AS TEXT)", "sqlite_json_extract('{\"c\":-1e-400}', '$.c')"},
    {"CAST(json_extract('{\"d\":true,\"e\":false}', '$.d') AS TEXT)", "sqlite_json_extract('{\"d\":true,\"e\":false}', '$.d')"},
    {"CAST(json_extract('{\"d\":true,\"e\":false}', '$.e') AS TEXT)", "sqlite_json_extract('{\"d\":true,\"e\":false}', '$.e')"},
    {"json_extract('{\"e\":null}', '$.e')", "sqlite_json_extract('{\"e\":null}', '$.e')"},
    {"json_extract('{\"f\": [1, 2, {\"g\": \"h\"}]}', '$.f')", "sqlite_json_extract('{\"f\": [1, 2, {\"g\": \"h\"}]}', '$.f')"},
    {"CAST(json_extract('{\"f\":[1,2,3]}', '$.f[1]') AS TEXT)", "sqlite_json_extract('{\"f\":[1,2,3]}', '$.f[1]')"},
    {"CAST(json_extract('{\"f\":[1,2,3]}', '$.f[#-1]') AS TEXT)", "sqlite_json_extract('{\"f\":[1,2,3]}', '$.f[#-1]')"},
    {"json_extract('{\"f\":[1,2,3]}', '$.f[3]')", "sqlite_json_extract('{\"f\":[1,2,3]}', '$.f[3]')"},
    {"json_extract('{\"a\":{\"b\":{\"c\":\"deep\"}}}', '$.a.b.c')", "sqlite_json_extract('{\"a\":{\"b\":{\"c\":\"deep\"}}}', '$.a.b.c')"},
    {"json_extract('{\"a\":1}', '$.missing')", "sqlite_json_extract('{\"a\":1}', '$.missing')"},
    {"json_extract('{ \"a\" : [ 1 , \"x y\" ] }', '$')", "sqlite_json_extract('{ \"a\" : [ 1 , \"x y\" ] }', '$')"},
    {"json_extract('{\"a b\":\"sp\"}', '$.\"a b\"')", "sqlite_json_extract('{\"a b\":\"sp\"}', '$.\"a b\"')"},
    {"json_extract('{\"u\":\"\\u00e9\"}', '$.u')", "sqlite_json_extract('{\"u\":\"\\u00e9\"}', '$.u')"},
    {"json_extract('{\"a\":1,\"b\":[1, 2]}', '$.a', '$.b', '$.c')", "sqlite_json_extract('{\"a\":1,\"b\":[1, 2]}', '$.a', '$.b', '$.c')"},
    {"json_extract('[10,20]', '$[0]')", "sqlite_json_extract('[10,20]', '$[0]')::bigint"},
    {"json_extract('\"str\"', '$')", "sqlite_json_extract('\"str\"', '$')"},
    {"json_extract(NULL, '$')", "sqlite_json_extract(NULL, '$')"},
    {"'{\"a\":{\"b\":1}}' -> 'a'", "sqlite_json_arrow('{\"a\":{\"b\":1}}', 'a')"},
    {"'{\"a\":{\"b\":1}}' -> '$.a.b'", "sqlite_json_arrow('{\"a\":{\"b\":1}}', '$.a.b')"},
    {"'[1,2,3]' -> 1", "sqlite_json_arrow('[1,2,3]', 1)"},
    {"'[1,2,3]' -> -1", "sqlite_json_arrow('[1,2,3]', -1)"},
    {"'[1,2,3]' -> '[0]'", "sqlite_json_arrow('[1,2,3]', '[0]')"},
    {"'{\"a\":\"x\"}' -> 'a'", "sqlite_json_arrow('{\"a\":\"x\"}', 'a')"},
    {"'{\"a\":1.50}' -> 'a'", "sqlite_json_arrow('{\"a\":1.50}', 'a')"},
    {"'{\"a\":[1, 2]}' -> 'a'", "sqlite_json_arrow('{\"a\":[1, 2]}', 'a')"},
    {"'{\"a\":1}' -> 'missing'", "sqlite_json_arrow('{\"a\":1}', 'missing')"},
    {"'{\"pv:SyncedViewAt\":5}' -> 'pv:SyncedViewAt'", "sqlite_json_arrow('{\"pv:SyncedViewAt\":5}', 'pv:SyncedViewAt')"},
    {"CAST('{\"pv:SyncedViewAt\":5}' ->> 'pv:SyncedViewAt' AS TEXT)", "sqlite_json_arrow2('{\"pv:SyncedViewAt\":5}', 'pv:SyncedViewAt')"},
    {"CAST('{\"ma:orientation\":\"90\"}' ->> 'ma:orientation' AS TEXT)", "sqlite_json_arrow2('{\"ma:orientation\":\"90\"}', 'ma:orientation')"},
    {"CAST('{\"a\":1.50}' ->> 'a' AS TEXT)", "sqlite_json_arrow2('{\"a\":1.50}', 'a')"},
    {"'{\"a\":\"x\"}' ->> 'a'", "sqlite_json_arrow2('{\"a\":\"x\"}', 'a')"},
    {"'{\"a\":null}' ->> 'a'", "sqlite_json_arrow2('{\"a\":null}', 'a')"},
    {"CAST('[5,6]' ->> 0 AS TEXT)", "sqlite_json_arrow2('[5,6]', 0)"},
    {"json_valid('{\"a\":1}')", "sqlite_json_valid('{\"a\":1}')"},
    {"json_valid('{a:1}')", "sqlite_json_valid('{a:1}')"},
    {"json_valid('')", "sqlite_json_valid('')"},
    {"json_valid(' [1] ')", "sqlite_json_valid(' [1] ')"},
    {"json_valid(NULL)", "sqlite_json_valid(NULL)"},
    {"json_type('{\"a\":[1]}', '$.a')", "sqlite_json_type('{\"a\":[1]}', '$.a')"},
    {"json_type('{\"a\":[1]}')", "sqlite_json_type('{\"a\":[1]}')"},
    {"json_type('1.5')", "sqlite_json_type('1.5')"},
    {"json_type('-7')", "sqlite_json_type('-7')"},
    {"json_type('\"x\"')", "sqlite_json_type('\"x\"')"},
    {"json_type('true')", "sqlite_json_type('true')"},
    {"json_type('null')", "sqlite_json_type('null')"},
    {"json_type('{\"a\":1}', '$.b')", "sqlite_json_type('{\"a\":1}', '$.b')"},
    {"json_array_length('[1,2,3]')", "sqlite_json_array_length('[1,2,3]')"},
    {"json_array_length('{\"a\":[1,2]}', '$.a')", "sqlite_json_array_length('{\"a\":[1,2]}', '$.a')"},
    {"json_array_length('{}')", "sqlite_json_array_length('{}')"},
    {"json_array_length('{}', '$.x')", "sqlite_json_array_length('{}', '$.x')"},
    /* concat_ws */
    {"concat_ws(',', 'a', NULL, 'b')", "sqlite_concat_ws(',', 'a', NULL, 'b')"},
    {"concat_ws(NULL, 'a', 'b')", "sqlite_concat_ws(NULL, 'a', 'b')"},
    {"concat_ws('', 'a', 'b')", "sqlite_concat_ws('', 'a', 'b')"},
    {"concat_ws(' ', 'x')", "sqlite_concat_ws(' ', 'x')"},
    {"concat_ws(' ', NULL, NULL)", "sqlite_concat_ws(' ', NULL, NULL)"},
    {"concat_ws('-', 1, 2.5, 0.1)", "sqlite_concat_ws('-', sqlite_text(1), sqlite_text(2.5), sqlite_text(0.1))"},
    /* edit distances (not in the test SQLite: expected values) */
    {"3", "sqlite_levenshtein('kitten','sitting')"},
    {"2", "sqlite_levenshtein('flaw','lawn')"},
    {"3", "sqlite_levenshtein('','abc')"},
    {"0", "sqlite_levenshtein('same','same')"},
    {"1", "sqlite_levenshtein('h\xc3\xa9llo','hello')"},
    {"NULL", "sqlite_levenshtein(NULL,'a')"},
    {"400", "sqlite_editdist3('kitten','sitting')"},
    {"200", "sqlite_editdist3('','ab')"},
    {"0", "sqlite_editdist3('abc','abc')"},
    /* collations (ICU and Plex's naturalsort are not in the test SQLite: expected values) */
    {"'abc' = 'ABC' COLLATE NOCASE", "'abc' = 'ABC' COLLATE pgplex.nocase"},
    {"'abc' = 'abd' COLLATE NOCASE", "'abc' = 'abd' COLLATE pgplex.nocase"},
    {"(SELECT count(DISTINCT column1 COLLATE NOCASE) FROM (VALUES ('Abc'),('aBC'),('x')) v)",
     "(SELECT count(*) FROM (SELECT DISTINCT column1 COLLATE pgplex.nocase FROM (VALUES ('Abc'),('aBC'),('x')) v) d)"},
    {"'a1,a2,a10,b1'", "(SELECT string_agg(x, ',' ORDER BY x COLLATE pgplex.naturalsort) FROM (VALUES ('a10'),('b1'),('a2'),('a1')) v(x))"},
    {"'file9.txt,file10.txt,file100.txt'", "(SELECT string_agg(x, ',' ORDER BY x COLLATE pgplex.naturalsort) FROM (VALUES ('file100.txt'),('file9.txt'),('file10.txt')) v(x))"},
    {"'a,A,b,B,e,\xc3\xa9,z'", "(SELECT string_agg(x, ',' ORDER BY x COLLATE pgplex.icu_root) FROM (VALUES ('b'),('z'),('A'),('\xc3\xa9'),('a'),('B'),('e')) v(x))"},
    {"'cote,cot\xc3\xa9,c\xc3\xb4te,c\xc3\xb4t\xc3\xa9'", "(SELECT string_agg(x, ',' ORDER BY x COLLATE pgplex.icu_root) FROM (VALUES ('c\xc3\xb4t\xc3\xa9'),('cote'),('c\xc3\xb4te'),('cot\xc3\xa9')) v(x))"},
};

/* FTS: documents (docid = index + 1) and MATCH queries, compared with an fts4 unicode61 table */
static const char *fts_docs[] = {
    "The Quick Brown Fox",
    "Caf\xc3\xa9 Society",
    "Assassin's Creed: Unity",
    "Pok\xc3\xa9mon \xe2\x80\x94 Detective Pikachu",
    "Stra\xc3\x9f" "e nach \xc3\x85lesund",
    "hello-world 2049",
    "\xce\x95\xce\xbb\xce\xbb\xce\xb7\xce\xbd\xce\xb9\xce\xba\xce\xac \xce\xb3\xcf\x81\xce\xac\xce\xbc\xce\xbc\xce\xb1\xcf\x84\xce\xb1",
    "M\xc3\xb6tley Cr\xc3\xbc" "e \xe2\x80\x93 Dr. Feelgood",
};
static const struct {
    int doc;
    const char *q;
} fts_cases[] = {
    {1, "quick"}, {1, "QUICK"}, {1, "qui*"}, {1, "quick fox"}, {1, "\"quick brown\""}, {1, "\"brown quick\""},
    {1, "quick OR cat"}, {1, "cat OR dog"}, {1, "quick NOT fox"}, {1, "quick NOT cat"}, {1, "quick AND fox"},
    {1, "(quick OR cat) fox"}, {1, "(cat OR dog) fox"}, {1, "cat OR quick fox"}, {1, "quick fox OR cat"},
    {1, "\"quick br*\""}, {1, "c:quick"}, {1, "the"}, {1, "Quick-Brown"}, {1, "quick -cat"}, {2, "cafe"},
    {2, "CAF\xc3\x89"}, {2, "caf\xc3\xa9 society"}, {2, "soc*"}, {3, "assassin*"}, {3, "Assassin*"},
    {3, "assassin's"}, {3, "unity"}, {3, "creed unity"}, {3, "\"creed unity\""}, {4, "pokemon"},
    {4, "pikachu detective"}, {5, "alesund"}, {5, "stra\xc3\x9f" "e"}, {6, "2049"}, {6, "world"},
    {6, "hello world"}, {6, "\"hello world\""}, {6, "hello-world"}, {6, "204*"},
    {7, "\xce\xb3\xcf\x81\xce\xac\xce\xbc\xce\xbc\xce\xb1\xcf\x84\xce\xb1"}, {8, "motley crue"},
    {8, "feelgood"}, {8, "dr"}, {1, "pikachu"}, {2, "fox"}, {1, "quick NEAR fox"}, {1, "quick NEAR/1 fox"},
    {1, "fox NEAR quick"}, {1, "quick NEAR cat"}, {1, "quick near fox"},
};

/* s as an SQL string literal; out has room for 2 * strlen(s) + 3 */
static void sql_quote(char *out, const char *s)
{
    *out++ = '\'';
    for (; *s; s++) {
        if (*s == '\'') *out++ = '\'';
        *out++ = *s;
    }
    *out++ = '\'';
    *out = 0;
}

static void notice_ignore(void *arg, const char *msg) { (void)arg, (void)msg; }

static PGconn *pg_open(const char *conninfo, const char *dbname)
{
    const char *k[] = {"dbname", "dbname", NULL};
    const char *v[] = {conninfo, dbname, NULL};
    PGconn *c = PQconnectdbParams(k, v, 1);
    if (PQstatus(c) != CONNECTION_OK) {
        fprintf(stderr, "connect %s: %s", dbname ? dbname : "(default)", PQerrorMessage(c));
        PQfinish(c);
        return NULL;
    }
    PQsetNoticeProcessor(c, notice_ignore, NULL);
    return c;
}

static int pg_ok(PGconn *c, const char *sql)
{
    PGresult *r = PQexec(c, sql);
    ExecStatusType st = PQresultStatus(r);
    int ok = st == PGRES_COMMAND_OK || st == PGRES_TUPLES_OK;
    if (!ok) fprintf(stderr, "pg: %s\n  in: %.200s\n", PQresultErrorMessage(r), sql);
    PQclear(r);
    return ok;
}

static void val_free(val *v)
{
    free(v->s);
    v->s = NULL;
}

static int hexval(int c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; }

static int sqlite_eval(sqlite3 *db, const char *expr, val *out, char *err, size_t errn)
{
    char sql[4096];
    sqlite3_stmt *st;
    memset(out, 0, sizeof(*out));
    snprintf(sql, sizeof sql, "SELECT %s", expr);
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) {
        snprintf(err, errn, "%s", sqlite3_errmsg(db));
        return 0;
    }
    if (sqlite3_step(st) != SQLITE_ROW) {
        snprintf(err, errn, "%s", sqlite3_errmsg(db));
        sqlite3_finalize(st);
        return 0;
    }
    out->type = sqlite3_column_type(st, 0);
    switch (out->type) {
    case SQLITE_INTEGER: out->i = sqlite3_column_int64(st, 0); break;
    case SQLITE_FLOAT: out->r = sqlite3_column_double(st, 0); break;
    case SQLITE_TEXT:
    case SQLITE_BLOB: {
        const void *p = out->type == SQLITE_TEXT ? (const void *)sqlite3_column_text(st, 0) : sqlite3_column_blob(st, 0);
        out->n = sqlite3_column_bytes(st, 0);
        out->s = malloc((size_t)out->n + 1);
        if (out->n) memcpy(out->s, p, (size_t)out->n);
        out->s[out->n] = 0;
        break;
    }
    }
    sqlite3_finalize(st);
    return 1;
}

static int pg_eval(PGconn *c, const char *expr, val *out, char *err, size_t errn)
{
    char sql[4096];
    memset(out, 0, sizeof(*out));
    snprintf(sql, sizeof sql, "SELECT %s", expr);
    PGresult *r = PQexec(c, sql);
    if (PQresultStatus(r) != PGRES_TUPLES_OK) {
        snprintf(err, errn, "%s", PQresultErrorMessage(r));
        PQclear(r);
        return 0;
    }
    const char *s = PQgetvalue(r, 0, 0);
    if (PQgetisnull(r, 0, 0)) {
        out->type = SQLITE_NULL;
    } else {
        switch (PQftype(r, 0)) {
        case 16: out->type = SQLITE_INTEGER; out->i = s[0] == 't'; break;
        case 20: case 21: case 23: out->type = SQLITE_INTEGER; out->i = strtoll(s, NULL, 10); break;
        case 700: case 701: out->type = SQLITE_FLOAT; out->r = strtod(s, NULL); break;
        case 1700: /* numeric: as the engine converts it */
            if (strpbrk(s, ".eE")) { out->type = SQLITE_FLOAT; out->r = strtod(s, NULL); }
            else { out->type = SQLITE_INTEGER; out->i = strtoll(s, NULL, 10); }
            break;
        case 17: { /* bytea, hex output */
            size_t n = (strlen(s) - 2) / 2;
            out->type = SQLITE_BLOB;
            out->n = (int)n;
            out->s = malloc(n + 1);
            for (size_t i = 0; i < n; i++) out->s[i] = (char)(hexval(s[2 + 2 * i]) * 16 + hexval(s[3 + 2 * i]));
            out->s[n] = 0;
            break;
        }
        default:
            out->type = SQLITE_TEXT;
            out->n = PQgetlength(r, 0, 0);
            out->s = strdup(s);
        }
    }
    PQclear(r);
    return 1;
}

static int val_eq(const val *a, const val *b)
{
    if (a->type != b->type) return 0;
    switch (a->type) {
    case SQLITE_INTEGER: return a->i == b->i;
    case SQLITE_FLOAT:
        if (a->r == b->r) return 1;
        if (isnan(a->r) || isnan(b->r) || isinf(a->r) || isinf(b->r)) return 0;
        return fabs(a->r - b->r) <= 1e-12 * fmax(fabs(a->r), fabs(b->r));
    case SQLITE_TEXT:
    case SQLITE_BLOB: return a->n == b->n && memcmp(a->s, b->s, (size_t)a->n) == 0;
    default: return 1;
    }
}

static void val_show(const val *v, char *buf, size_t n)
{
    switch (v->type) {
    case SQLITE_INTEGER: snprintf(buf, n, "integer %lld", v->i); break;
    case SQLITE_FLOAT: snprintf(buf, n, "real %.17g", v->r); break;
    case SQLITE_TEXT: snprintf(buf, n, "text '%s'", v->s); break;
    case SQLITE_BLOB: {
        int k = snprintf(buf, n, "blob x'");
        for (int i = 0; i < v->n && (size_t)k + 4 < n; i++) k += snprintf(buf + k, n - (size_t)k, "%02x", (unsigned char)v->s[i]);
        snprintf(buf + k, n - (size_t)k, "'");
        break;
    }
    default: snprintf(buf, n, "null");
    }
}

static void compare(sqlite3 *db, PGconn *pg, const char *sq, const char *pgx, int *ncases)
{
    val a, b;
    char err[512], sa[600], sb[600];
    (*ncases)++;
    t_run++;
    if (!sqlite_eval(db, sq, &a, err, sizeof err)) {
        t_failed++;
        fprintf(stderr, "sqlite error: %s\n  in: %s\n", err, sq);
        return;
    }
    if (!pg_eval(pg, pgx, &b, err, sizeof err)) {
        t_failed++;
        fprintf(stderr, "pg error: %s  in: %s\n", err, pgx);
        val_free(&a);
        return;
    }
    if (!val_eq(&a, &b)) {
        t_failed++;
        val_show(&a, sa, sizeof sa);
        val_show(&b, sb, sizeof sb);
        fprintf(stderr, "mismatch: %s -> %s\n          %s -> %s\n", sq, sa, pgx, sb);
    }
    val_free(&a);
    val_free(&b);
}

/* "?" in tmpl is replaced by each untyped argument kind in turn; the call must resolve */
enum { K_STR = 1, K_INT = 2, K_NULL = 4, K_PARAM = 8, K_NUMSTR = 16 };
static const struct {
    const char *tmpl;
    int kinds;
} resolve_cases[] = {
#define ANY (K_STR | K_INT | K_NULL | K_PARAM)
#define TXT (K_STR | K_NULL | K_PARAM)
#define NUM (K_NUMSTR | K_INT | K_NULL | K_PARAM)
    {"sqlite_text(?)", ANY}, {"sqlite_truthy(?)", ANY}, {"sqlite_typeof(?)", ANY}, {"sqlite_length(?)", ANY},
    {"sqlite_hex(?)", ANY}, {"sqlite_cast_int(?)", ANY}, {"sqlite_cast_real(?)", ANY},
    {"sqlite_cast_numeric(?)", ANY}, {"sqlite_cast_blob(?)", ANY}, {"sqlite_instr(?, 'a')", TXT},
    {"sqlite_instr('a', ?)", TXT}, {"sqlite_substr(?, 2)", ANY}, {"sqlite_substr(?, 2, 1)", ANY},
    {"sqlite_substr('abc', ?)", NUM}, {"sqlite_substr('abc', 1, ?)", NUM}, {"sqlite_round(?)", NUM | K_STR},
    {"sqlite_round(?, 1)", NUM | K_STR}, {"sqlite_round(1.5, ?)", NUM}, {"sqlite_randomblob(?)", NUM},
    {"sqlite_unhex(?)", TXT}, {"sqlite_unhex(?, ' ')", TXT}, {"sqlite_unhex('61', ?)", TXT},
    {"sqlite_char(?)", NUM}, {"sqlite_char(65, ?)", NUM}, {"sqlite_unicode(?)", TXT},
    {"sqlite_printf(?)", TXT}, {"sqlite_printf(?, 'x')", TXT}, {"sqlite_printf('%s', ?)", TXT},
    {"sqlite_printf('%s', 'a', ?)", TXT}, {"sqlite_format(?, 'x')", TXT}, {"sqlite_max(?, 'b')", TXT},
    {"sqlite_max(?, 1)", NUM}, {"sqlite_max(?, 1.5)", NUM}, {"sqlite_min(?, 'b')", TXT}, {"sqlite_min(?, 1)", NUM},
    {"sqlite_group_concat(?)", ANY}, {"sqlite_group_concat(?, ', ')", ANY}, {"sqlite_group_concat('a', ?)", TXT},
    {"sqlite_total(?)", ANY}, {"sqlite_any_value(?)", ANY}, {"sqlite_div(?, 2)", ANY}, {"sqlite_div(7, ?)", ANY},
    {"sqlite_div(7.5, ?)", ANY}, {"sqlite_div(?, 2.5)", ANY}, {"sqlite_mod(?, 2)", ANY}, {"sqlite_mod(7, ?)", ANY},
    {"sqlite_mod(?, 2.5)", ANY}, {"sqlite_div(?, ?)", ANY}, {"sqlite_mod(?, ?)", ANY}, {"sqlite_glob(?, 'a')", TXT},
    {"sqlite_glob('a', ?)", TXT}, {"sqlite_like(?, 'a')", TXT}, {"sqlite_like('a', ?)", TXT},
    {"sqlite_like('a', 'a', ?)", TXT}, {"sqlite_strftime(?)", TXT}, {"sqlite_strftime(?, 'now')", TXT},
    {"sqlite_strftime('%s', ?)", ANY}, {"sqlite_strftime('%s', ?, 'utc')", ANY},
    {"sqlite_strftime('%s', 'now', ?)", TXT}, {"sqlite_date(?)", ANY}, {"sqlite_date(?, '+1 day')", ANY},
    {"sqlite_date('now', ?)", TXT}, {"sqlite_time(?)", ANY}, {"sqlite_datetime(?)", ANY},
    {"sqlite_datetime(?, 'unixepoch')", ANY}, {"sqlite_julianday(?)", ANY}, {"sqlite_unixepoch(?)", ANY},
    {"sqlite_json_extract(?, '$')", TXT}, {"sqlite_json_extract('{}', ?)", TXT},
    {"sqlite_json_extract('{}', '$', ?)", TXT}, {"sqlite_json_arrow(?, 'a')", TXT},
    {"sqlite_json_arrow('{}', ?)", ANY}, {"sqlite_json_arrow2(?, 'a')", TXT}, {"sqlite_json_arrow2('{}', ?)", ANY},
    {"sqlite_json_valid(?)", TXT}, {"sqlite_json_type(?)", TXT}, {"sqlite_json_type('{}', ?)", TXT},
    {"sqlite_json_array_length(?)", TXT}, {"sqlite_json_array_length('[]', ?)", TXT},
    {"sqlite_concat_ws(?, 'a')", TXT}, {"sqlite_concat_ws(',', ?)", TXT}, {"sqlite_concat_ws(',', 'a', ?)", TXT},
    {"sqlite_levenshtein(?, 'a')", TXT}, {"sqlite_levenshtein('a', ?)", TXT}, {"sqlite_editdist3(?, 'a')", TXT},
    {"sqlite_editdist3('a', ?)", TXT}, {"sqlite_fts_match(?, 'a')", TXT}, {"sqlite_fts_match('a', ?)", TXT},
#undef ANY
#undef TXT
#undef NUM
};

static void check_resolution(PGconn *pg)
{
    static const struct {
        int kind;
        const char *lit;
    } kinds[] = {{K_STR, "'abc'"}, {K_NUMSTR, "'1'"}, {K_INT, "5"}, {K_NULL, "NULL"}, {K_PARAM, "$%d"}};
    int n = 0;
    for (size_t i = 0; i < sizeof resolve_cases / sizeof *resolve_cases; i++) {
        for (size_t k = 0; k < sizeof kinds / sizeof *kinds; k++) {
            if (!(resolve_cases[i].kinds & kinds[k].kind)) continue;
            char sql[512], *o = sql;
            int param = 0;
            o += sprintf(o, "SELECT ");
            for (const char *t = resolve_cases[i].tmpl; *t; t++) {
                if (*t != '?') { *o++ = *t; continue; }
                o += sprintf(o, kinds[k].lit, ++param);
            }
            *o = 0;
            PGresult *r = PQprepare(pg, "", sql, 0, NULL);
            n++;
            t_run++;
            if (PQresultStatus(r) != PGRES_COMMAND_OK) {
                t_failed++;
                fprintf(stderr, "resolution: %s\n  %s", sql, PQresultErrorMessage(r));
            }
            PQclear(r);
        }
    }
    fprintf(stderr, "overload resolution: %d calls\n", n);
}

/* Plex has COLLATE NOCASE columns (tags.tag, metadata_items.title_sort): the runtime must work,
 * with binary semantics, on arguments of the nondeterministic collation pgplex.nocase. "@" is the
 * value; the result is compared as text. */
static void check_nocase(PGconn *pg)
{
    static const struct {
        const char *tmpl, *val, *want;
    } c[] = {
        {"sqlite_truthy(@)", "'abc'", "false"},
        {"sqlite_truthy(@)", "' 0.5x'", "true"},
        {"sqlite_instr(@, 'B')", "'abc'", "0"},
        {"sqlite_cast_int(@)", "'12x'", "12"},
        {"sqlite_cast_real(@)", "'1.5x'", "1.5"},
        {"sqlite_cast_numeric(@)", "' 7 '", "7"},
        {"sqlite_div(@, '2')", "'7'", "3"},
        {"sqlite_mod(@, 4)", "'7'", "3"},
        {"sqlite_round(@)", "'2.5'", "3"},
        {"sqlite_unhex(@)", "'6162'", "\\x6162"},
        {"sqlite_unhex(@, ' ')", "'61 62'", "\\x6162"},
        {"sqlite_printf(@, '255', '255', 'a''b')", "'%x|%X|%q'", "ff|FF|a''b"},
        {"sqlite_printf('%s|%d', @, @)", "'12abc'", "12abc|12"},
        {"sqlite_like('A%', @)", "'abc'", "true"},
        {"sqlite_like('a\\%', @, '\\')", "'a%'", "true"},
        {"sqlite_glob('a*', @)", "'ABC'", "false"},
        {"sqlite_datetime(@, '+1 day')", "'2024-01-01 10:00:00'", "2024-01-02 10:00:00"},
        {"sqlite_strftime(@, '2024-01-02 03:04:05')", "'%m %M'", "01 04"},
        {"sqlite_date('2024-01-01', @)", "'+1 MONTH'", "2024-02-01"},
        {"sqlite_json_extract(@, '$.a')", "'{\"a\":1}'", "1"},
        {"sqlite_json_arrow2('{\"a\":\"x\"}', @)", "'a'", "x"},
        {"sqlite_json_type(@)", "'[1]'", "array"},
        {"sqlite_levenshtein(@, 'A')", "'a'", "1"},
        {"sqlite_editdist3(@, 'A')", "'a'", "150"},
        {"sqlite_fts_match(@, 'quick fox')", "'The Quick Fox'", "true"},
        {"sqlite_fts_match('The Quick Fox', @)", "'quick or cat'", "false"},
        {"sqlite_max(@, 'B')", "'a'", "a"},
        {"(SELECT sqlite_group_concat(x, @) FROM (VALUES ('a'), ('b')) v(x))", "'-'", "a-b"},
    };
    for (size_t i = 0; i < sizeof c / sizeof *c; i++) {
        char expr[512], sql[1024], *o = expr;
        for (const char *t = c[i].tmpl; *t; t++) {
            if (*t == '@') o += sprintf(o, "nc.n");
            else *o++ = *t;
        }
        *o = 0;
        snprintf(sql, sizeof sql, "SELECT (%s)::text COLLATE \"C\" FROM (SELECT %s COLLATE pgplex.nocase AS n) nc", expr,
                 c[i].val);
        PGresult *r = PQexec(pg, sql);
        if (PQresultStatus(r) != PGRES_TUPLES_OK) {
            t_run++;
            t_failed++;
            fprintf(stderr, "nocase: %s\n  %s", sql, PQresultErrorMessage(r));
        } else {
            CHECK_STR(PQgetisnull(r, 0, 0) ? NULL : PQgetvalue(r, 0, 0), c[i].want);
        }
        PQclear(r);
    }
}

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

static void bench(PGconn *pg, const char *label, const char *sql)
{
    double t0 = now_ms();
    int ok = pg_ok(pg, sql);
    double t1 = now_ms();
    CHECK(ok);
    fprintf(stderr, "bench %-42s %8.1f ms / 100k calls\n", label, t1 - t0);
}

int main(void)
{
    const char *conninfo = test_pg();
    if (!conninfo) {
        fprintf(stderr, "PGPLEX_TEST_PG not set: skipped\n");
        return 0;
    }
    /* one database per process: other runs may use the same server at the same time */
    char dbname[64], sql[256];
    snprintf(dbname, sizeof dbname, "runtime_test_%ld", (long)getpid());
    PGconn *admin = pg_open(conninfo, NULL);
    if (!admin) return 1;
    snprintf(sql, sizeof sql, "DROP DATABASE IF EXISTS %s", dbname);
    CHECK(pg_ok(admin, sql));
    snprintf(sql, sizeof sql, "CREATE DATABASE %s TEMPLATE template0 ENCODING 'UTF8'", dbname);
    CHECK(pg_ok(admin, sql));
    PGconn *pg = pg_open(conninfo, dbname);
    if (!pg) return 1;

    /* installed twice: the second run must be a no-op that succeeds */
    CHECK(pg_ok(pg, pgplex_sql_pgplex_runtime));
    CHECK(pg_ok(pg, pgplex_sql_pgplex_runtime));
    PGresult *r = PQexec(pg, "SELECT value FROM pgplex.meta WHERE key = 'runtime_version'");
    CHECK(PQresultStatus(r) == PGRES_TUPLES_OK && PQntuples(r) == 1 && atoi(PQgetvalue(r, 0, 0)) > 0);
    PQclear(r);
    CHECK(pg_ok(pg, "INSERT INTO pgplex.schema_objects (type, name, tbl_name, sql) VALUES ('table', 't', 't', 'CREATE TABLE t(a)')"));
    CHECK(pg_ok(pg, "SET search_path = public, pgplex"));

    check_resolution(pg);
    check_nocase(pg);

    /* group_concat(x) must be linear: the text-state version needed minutes here */
    CHECK(pg_ok(pg, "SET statement_timeout = '20s'"));
    r = PQexec(pg, "SELECT sqlite_group_concat(g) = string_agg(g::text, ','), "
                   "sqlite_group_concat(g::text) = string_agg(g::text, ',') FROM generate_series(1::bigint, 200000) g");
    CHECK(PQresultStatus(r) == PGRES_TUPLES_OK && !strcmp(PQgetvalue(r, 0, 0), "t") && !strcmp(PQgetvalue(r, 0, 1), "t"));
    if (PQresultStatus(r) != PGRES_TUPLES_OK) fprintf(stderr, "group_concat: %s", PQresultErrorMessage(r));
    PQclear(r);
    CHECK(pg_ok(pg, "RESET statement_timeout"));

    sqlite3 *db;
    CHECK(sqlite3_open(":memory:", &db) == SQLITE_OK);
    CHECK(sqlite3_exec(db, "CREATE VIRTUAL TABLE ft USING fts4(c, tokenize=unicode61 \"remove_diacritics=2\")", NULL,
                       NULL, NULL) == SQLITE_OK);
    for (size_t i = 0; i < sizeof fts_docs / sizeof *fts_docs; i++) {
        sqlite3_stmt *st;
        CHECK(sqlite3_prepare_v2(db, "INSERT INTO ft(docid, c) VALUES (?, ?)", -1, &st, NULL) == SQLITE_OK);
        sqlite3_bind_int(st, 1, (int)i + 1);
        sqlite3_bind_text(st, 2, fts_docs[i], -1, SQLITE_STATIC);
        CHECK(sqlite3_step(st) == SQLITE_DONE);
        sqlite3_finalize(st);
    }

    int ncases = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) compare(db, pg, cases[i].sq, cases[i].pg, &ncases);
    for (size_t i = 0; i < sizeof fts_cases / sizeof *fts_cases; i++) {
        char sq[512], pgx[512], doc[256], q[256];
        sql_quote(doc, fts_docs[fts_cases[i].doc - 1]);
        sql_quote(q, fts_cases[i].q);
        snprintf(sq, sizeof sq, "(SELECT count(*) FROM ft WHERE ft MATCH %s AND docid = %d)", q, fts_cases[i].doc);
        snprintf(pgx, sizeof pgx, "sqlite_fts_match(%s, %s)", doc, q);
        compare(db, pg, sq, pgx, &ncases);
    }
    fprintf(stderr, "differential: %d cases\n", ncases);
    CHECK(ncases >= 300);
    sqlite3_close(db);

    /* plausibility only for values that move */
    val v;
    char err[256];
    CHECK(pg_eval(pg, "sqlite_unixepoch() BETWEEN 1700000000 AND 4102444800", &v, err, sizeof err) && v.i == 1);
    CHECK(pg_eval(pg, "abs(sqlite_julianday('now') - sqlite_julianday()) < 0.0001", &v, err, sizeof err) && v.i == 1);
    CHECK(pg_eval(pg, "sqlite_typeof(sqlite_random())", &v, err, sizeof err) && v.s && !strcmp(v.s, "integer"));
    val_free(&v);
    CHECK(pg_eval(pg, "sqlite_length(sqlite_randomblob(16))", &v, err, sizeof err) && v.i == 16);
    CHECK(pg_eval(pg, "sqlite_length(sqlite_randomblob(0))", &v, err, sizeof err) && v.i == 1);

    bench(pg, "sqlite_truthy(text)",
          "SELECT count(*) FROM generate_series(1, 100000) g WHERE sqlite_truthy(g::text)");
    bench(pg, "sqlite_truthy(bigint)",
          "SELECT count(*) FROM generate_series(1::bigint, 100000) g WHERE sqlite_truthy(g)");
    bench(pg, "sqlite_instr(text, text)",
          "SELECT sum(sqlite_instr('abcdefgh' || g, '9')) FROM generate_series(1, 100000) g");
    bench(pg, "sqlite_div(bigint, bigint)",
          "SELECT sum(sqlite_div(g, 7)) FROM generate_series(1::bigint, 100000) g");
    bench(pg, "baseline: strpos(text, text)",
          "SELECT sum(strpos('abcdefgh' || g, '9')) FROM generate_series(1, 100000) g");

    PQfinish(pg);
    snprintf(sql, sizeof sql, "DROP DATABASE %s", dbname);
    CHECK(pg_ok(admin, sql));
    PQfinish(admin);
    TEST_DONE();
}
