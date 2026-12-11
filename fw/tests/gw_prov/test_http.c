#include "gw_prov_http.h"
#include "gw_prov_config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static unsigned checks;
#define CHECK(x) do { assert(x); ++checks; } while (0)

#define HOST "Host: " GW_PROV_AP_HOST "\r\n"
#define CANARY "Canary-pw-7Q!x"

static int parse(const char *s, struct gw_http_req *req)
{
    return gw_http_parse(s, strlen(s), req);
}

static int parse_code(const char *s)
{
    struct gw_http_req req;

    return parse(s, &req);
}

/* ---------------------------------------------------------------- parser */

static void request_line(void)
{
    static const struct { const char *req; enum gw_http_method m; enum gw_http_route r; } ok[] = {
        { "GET / HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_MAIN },
        { "GET / HTTP/1.0\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_MAIN },
        { "GET /wait HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_WAIT },
        { "GET /status HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_STATUS },
        { "POST /save HTTP/1.1\r\n" HOST "Content-Length: 0\r\n\r\n", GW_HTTP_POST, GW_HTTP_SAVE },
        { "POST /scan HTTP/1.1\r\n" HOST "Content-Length: 0\r\n\r\n", GW_HTTP_POST, GW_HTTP_SCAN },
        { "POST /finish HTTP/1.1\r\n" HOST "Content-Length: 0\r\n\r\n", GW_HTTP_POST, GW_HTTP_FINISH },
        /* Unknown paths, wrong method and query strings redirect to "/". */
        { "GET /generate_204 HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "GET /hotspot-detect.html HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "GET /?a=1 HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "GET /save HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "GET /status/ HTTP/1.1\r\n" HOST "\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "POST / HTTP/1.1\r\n" HOST "Content-Length: 0\r\n\r\n", GW_HTTP_POST, GW_HTTP_REDIRECT },
        /* Captive detection: any other Host redirects, also on valid paths. */
        { "GET / HTTP/1.1\r\nHost: connectivitycheck.gstatic.com\r\n\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "GET /status HTTP/1.1\r\nHost: 192.168.43.1:8080\r\n\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },
        { "GET / HTTP/1.1\r\nHost: " GW_PROV_AP_HOST ":80\r\n\r\n", GW_HTTP_GET, GW_HTTP_MAIN },
        { "GET / HTTP/1.1\r\nHOST:\t" GW_PROV_AP_HOST " \t\r\n\r\n", GW_HTTP_GET, GW_HTTP_MAIN },
        { "GET / HTTP/1.0\r\n\r\n", GW_HTTP_GET, GW_HTTP_REDIRECT },             /* no Host */
        { "POST /save HTTP/1.1\r\nContent-Length: 0\r\n\r\n", GW_HTTP_POST, GW_HTTP_REDIRECT },
    };
    static const char *const bad[] = {
        "PUT / HTTP/1.1\r\n" HOST "\r\n", "get / HTTP/1.1\r\n" HOST "\r\n",
        "GET  / HTTP/1.1\r\n" HOST "\r\n", "GET / HTTP/2\r\n" HOST "\r\n",
        "GET / http/1.1\r\n" HOST "\r\n", "GET / HTTP/1.1 \r\n" HOST "\r\n",
        "GET HTTP/1.1\r\n" HOST "\r\n", "GET x HTTP/1.1\r\n" HOST "\r\n",
        "GET /a#b HTTP/1.1\r\n" HOST "\r\n", "GET /a\\b HTTP/1.1\r\n" HOST "\r\n",
        "GET /\x7f HTTP/1.1\r\n" HOST "\r\n", "GET /\x80 HTTP/1.1\r\n" HOST "\r\n",
        "GET /\x01 HTTP/1.1\r\n" HOST "\r\n", "GET /\t HTTP/1.1\r\n" HOST "\r\n",
        "\r\n", "GET\r\n\r\n",
    };
    struct gw_http_req req;
    size_t i;

    for (i = 0; i < sizeof(ok) / sizeof(ok[0]); ++i) {
        CHECK(parse(ok[i].req, &req) == 0);
        CHECK(req.method == ok[i].m && req.route == ok[i].r && req.body_len == 0);
    }
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(parse_code(bad[i]) == -1);
    CHECK(gw_http_parse(NULL, 0, &req) == -1);
    CHECK(gw_http_parse("GET", 3, NULL) == -1);
    /* An embedded NUL in the path is rejected (length-delimited input). */
    CHECK(gw_http_parse("GET /\0 HTTP/1.1\r\n" HOST "\r\n",
                        sizeof("GET /\0 HTTP/1.1\r\n" HOST "\r\n") - 1, &req) == -1);
}

static void headers(void)
{
    static const char *const bad[] = {
        "GET / HTTP/1.1\r\n" HOST HOST "\r\n",                        /* duplicate Host */
        "GET / HTTP/1.1\r\nHost:\r\n\r\n",                            /* empty Host */
        "GET / HTTP/1.1\r\nHost : x\r\n\r\n",                         /* space before colon */
        "GET / HTTP/1.1\r\n" HOST "X-A: 1\r\n folded\r\n\r\n",        /* obs-fold */
        "GET / HTTP/1.1\r\n" HOST "NoColon\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST ": v\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "X-A: a\x01" "b\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "X-A: a\x7f\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "X-A: a\rb\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Transfer-Encoding: chunked\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Expect: 100-continue\r\nContent-Length: 1\r\n\r\nx",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: text/plain\r\ncontent-type: text/plain\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data; boundary=\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data; boundary=a; boundary=b\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data; boundary=\"a\\b\"\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data; boundary=\"open\r\n\r\n",
        "GET / HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data; boundary="
        "12345678901234567890123456789012345678901234567890123456789012345678901\r\n\r\n",
    };
    struct gw_http_req req;
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(parse_code(bad[i]) == -1);
    CHECK(parse("GET / HTTP/1.1\r\n" HOST "X-Tab: a\tb\r\nUser-Agent: x y/1\r\n\r\n", &req) == 0);
    CHECK(req.route == GW_HTTP_MAIN && req.form == GW_HTTP_FORM_OTHER);
    CHECK(parse("POST /save HTTP/1.1\r\n" HOST
                "Content-Type: Application/X-WWW-Form-Urlencoded ; charset=UTF-8\r\n"
                "Content-Length: 3\r\n\r\nn=1", &req) == 0);
    CHECK(req.form == GW_HTTP_FORM_URLENCODED && req.body_len == 3 && memcmp(req.body, "n=1", 3) == 0);
    CHECK(parse("POST /save HTTP/1.1\r\n" HOST
                "Content-Type: multipart/form-data; boundary=\"ab cd\"\r\n"
                "Content-Length: 0\r\n\r\n", &req) == 0);
    CHECK(req.form == GW_HTTP_FORM_MULTIPART && req.boundary_len == 5 &&
          memcmp(req.boundary, "ab cd", 5) == 0);
    CHECK(parse("POST /save HTTP/1.1\r\n" HOST
                "Content-Type: multipart/form-data; charset=x; boundary=----X1\r\n"
                "Content-Length: 0\r\n\r\n", &req) == 0);
    CHECK(req.boundary_len == 6);
    CHECK(parse("POST /save HTTP/1.1\r\n" HOST "Content-Type: text/plain\r\nContent-Length: 0\r\n\r\n",
                &req) == 0 && req.form == GW_HTTP_FORM_OTHER);
}

static void content_length(void)
{
    static const char *const bad[] = {
        "POST /save HTTP/1.1\r\n" HOST "\r\n",                                   /* missing */
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: abc\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: -1\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: +1\r\n\r\nx",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 1 2\r\n\r\nx",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 0x1\r\n\r\nx",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length:\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 513\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 99999999999999999999999\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 18446744073709551617\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 1\r\nContent-Length: 1\r\n\r\nx",
        "GET / HTTP/1.1\r\n" HOST "Content-Length: 1\r\n\r\nx",                  /* GET body */
        /* Pipelining: bytes after the declared body are refused. */
        "POST /save HTTP/1.1\r\n" HOST "Content-Length: 1\r\n\r\nxy",
        "GET / HTTP/1.1\r\n" HOST "\r\nGET / HTTP/1.1\r\n" HOST "\r\n",
        "GET / HTTP/1.1\r\n" HOST "\r\n\r\n",
    };
    struct gw_http_req req;
    size_t i;

    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(parse_code(bad[i]) == -1);
    CHECK(parse("POST /save HTTP/1.1\r\n" HOST "Content-Length: 0005\r\n\r\nabcde", &req) == 0);
    CHECK(req.body_len == 5);
    CHECK(parse("GET / HTTP/1.1\r\n" HOST "Content-Length: 0\r\n\r\n", &req) == 0);
    /* A short body asks for more. */
    CHECK(parse("POST /save HTTP/1.1\r\n" HOST "Content-Length: 5\r\n\r\nabc", &req) == 1);
}

/* Every strict prefix of a valid request needs more data; the whole parses. */
static void split_reads(void)
{
    static const char *const reqs[] = {
        "GET /status HTTP/1.1\r\n" HOST "User-Agent: t\r\n\r\n",
        "POST /save HTTP/1.1\r\n" HOST "Content-Type: application/x-www-form-urlencoded\r\n"
        "Content-Length: 22\r\n\r\nn=manual&ssid=a&pass=b",
    };
    struct gw_http_req req;
    size_t i, n;

    for (i = 0; i < sizeof(reqs) / sizeof(reqs[0]); ++i) {
        size_t len = strlen(reqs[i]);

        for (n = 0; n < len; ++n)
            CHECK(gw_http_parse(reqs[i], n, &req) == 1);
        CHECK(gw_http_parse(reqs[i], len, &req) == 0);
    }
}

static size_t pad_request(char *buf, size_t total, const char *start, const char *tail)
{
    size_t a = strlen(start), b = strlen(tail), pad;

    assert(total >= a + b + 8);
    memcpy(buf, start, a);
    memcpy(buf + a, "X-P: ", 5);
    pad = total - a - b - 7;
    memset(buf + a + 5, 'p', pad);
    memcpy(buf + a + 5 + pad, "\r\n", 2);
    memcpy(buf + a + 7 + pad, tail, b);
    return total;
}

static void size_limits(void)
{
    static char buf[GW_HTTP_MAX_REQUEST + 2];
    struct gw_http_req req;
    size_t n;

    /* Exactly 1536 bytes is fine; 1537 is refused before parsing. */
    n = pad_request(buf, GW_HTTP_MAX_REQUEST, "GET / HTTP/1.1\r\n" HOST, "\r\n");
    CHECK(gw_http_parse(buf, n, &req) == 0 && req.route == GW_HTTP_MAIN);
    n = pad_request(buf, GW_HTTP_MAX_REQUEST + 1, "GET / HTTP/1.1\r\n" HOST, "\r\n");
    CHECK(gw_http_parse(buf, n, &req) == -1);
    /* A full buffer without the header terminator is final: -1, not "more". */
    n = pad_request(buf, GW_HTTP_MAX_REQUEST, "GET / HTTP/1.1\r\n" HOST, "ab");
    CHECK(gw_http_parse(buf, n, &req) == -1);
    CHECK(gw_http_parse(buf, n - 1, &req) == 1);
    /* Headers plus a 512-byte body at exactly 1536 bytes. */
    memset(buf, 'v', sizeof(buf));
    n = pad_request(buf, GW_HTTP_MAX_REQUEST - 512,
                    "POST /save HTTP/1.1\r\n" HOST "Content-Length: 512\r\n", "\r\n");
    CHECK(gw_http_parse(buf, GW_HTTP_MAX_REQUEST, &req) == 0 && req.body_len == 512);
}

static void size_limits_fixup(void)
{
    static char buf[GW_HTTP_MAX_REQUEST];
    struct gw_http_req req;
    size_t n;

    memset(buf, 'v', sizeof(buf));
    n = pad_request(buf, GW_HTTP_MAX_REQUEST - 512,
                    "POST /save HTTP/1.1\r\n" HOST "Content-Length: 512\r\n", "\r\n");
    CHECK(n == GW_HTTP_MAX_REQUEST - 512);
    CHECK(gw_http_parse(buf, GW_HTTP_MAX_REQUEST - 1, &req) == 1);
    /* Headers that leave no room for the declared body are refused at once. */
    n = pad_request(buf, GW_HTTP_MAX_REQUEST - 511,
                    "POST /save HTTP/1.1\r\n" HOST "Content-Length: 512\r\n", "\r\n");
    CHECK(gw_http_parse(buf, n, &req) == -1);
    CHECK(gw_http_deadline_expired(0, GW_HTTP_DEADLINE_MS - 1) == 0);
    CHECK(gw_http_deadline_expired(0, GW_HTTP_DEADLINE_MS) == 1);
    CHECK(gw_http_deadline_expired(UINT32_MAX - 10, GW_HTTP_DEADLINE_MS - 12) == 0);
    CHECK(gw_http_deadline_expired(UINT32_MAX - 10, GW_HTTP_DEADLINE_MS - 11) == 1);
}

/* ---------------------------------------------------------- form fields */

static void url_decode(void)
{
    static const struct { const char *in; int n; const char *out; } cases[] = {
        { "", 0, "" }, { "abc", 3, "abc" }, { "a+b", 3, "a b" }, { "%41%62", 2, "Ab" },
        { "%4a%4A", 2, "JJ" }, { "%25", 1, "%" }, { "%2B+", 2, "+ " }, { "%7e~", 2, "~~" },
        { "%00", -1, "" }, { "a%00b", -1, "" }, { "%zz", -1, "" }, { "%g0", -1, "" },
        { "%0g", -1, "" }, { "%", -1, "" }, { "%4", -1, "" }, { "ab%", -1, "" },
        { "ab%4", -1, "" }, { "%%41", -1, "" }, { "% 41", -1, "" },
    };
    uint8_t out[600];
    char big[GW_HTTP_MAX_BODY + 2];
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        memset(out, 0x5a, sizeof(out));
        CHECK(gw_url_decode(cases[i].in, strlen(cases[i].in), out, 64) == cases[i].n);
        if (cases[i].n > 0)
            CHECK(memcmp(out, cases[i].out, (size_t)cases[i].n) == 0);
    }
    CHECK(gw_url_decode("%ff%80", 6, out, 2) == 2 && out[0] == 0xff && out[1] == 0x80);
    CHECK(gw_url_decode("a\0b", 3, out, 8) == -1);          /* raw NUL */
    /* Exact capacity fits; one short fails and wipes what was written. */
    CHECK(gw_url_decode("secret", 6, out, 6) == 6);
    memset(out, 0x5a, sizeof(out));
    CHECK(gw_url_decode("secret", 6, out, 5) == -1);
    for (i = 0; i < 5; ++i)
        CHECK(out[i] == 0);
    CHECK(out[5] == 0x5a);
    memset(out, 0x5a, sizeof(out));
    CHECK(gw_url_decode("sec%zz", 6, out, 64) == -1 && out[0] == 0 && out[2] == 0);
    CHECK(gw_url_decode("", 0, NULL, 0) == 0);
    CHECK(gw_url_decode("a", 1, NULL, 0) == -1);
    CHECK(gw_url_decode("a", 1, NULL, 4) == -1);
    CHECK(gw_url_decode(NULL, 0, out, 4) == -1);
    memset(big, 'a', sizeof(big));
    CHECK(gw_url_decode(big, GW_HTTP_MAX_BODY, out, sizeof(out)) == (int)GW_HTTP_MAX_BODY);
    CHECK(gw_url_decode(big, GW_HTTP_MAX_BODY + 1, out, sizeof(out)) == -1);
}

static int field(const char *body, const char *key, uint8_t *out, size_t cap)
{
    return gw_form_field(body, strlen(body), key, out, cap);
}

static void form_fields(void)
{
    static const char body[] = "g=7&n=manual&ssid=My+Wi%2DFi%26%3D&sec=WPA2&pass=" CANARY "&x=";
    static const char *const bad_bodies[] = {
        "a=1&", "&a=1", "a=1&&b=2", "a", "a=1&b", "=1", "a=1&=2", "a=%zz&pass=x",
        "pass=x&a=%", "a=1&pass=x&pass=y", "pass=x&pa%73s=y", "a%00=1", "a=%00",
    };
    uint8_t out[80];
    size_t i;

    CHECK(field(body, "g", out, sizeof(out)) == 1 && out[0] == '7');
    CHECK(field(body, "n", out, sizeof(out)) == 6 && memcmp(out, "manual", 6) == 0);
    CHECK(field(body, "ssid", out, sizeof(out)) == 10 && memcmp(out, "My Wi-Fi&=", 10) == 0);
    CHECK(field(body, "pass", out, sizeof(out)) == (int)strlen(CANARY) &&
          memcmp(out, CANARY, strlen(CANARY)) == 0);
    CHECK(field(body, "x", out, sizeof(out)) == 0);           /* empty */
    CHECK(field(body, "missing", out, sizeof(out)) == 0);     /* absent */
    CHECK(field(body, "pas", out, sizeof(out)) == 0);         /* prefix key */
    CHECK(field(body, "passx", out, sizeof(out)) == 0);
    CHECK(field(body, "", out, sizeof(out)) == 0);
    CHECK(field("pa%73s=ok", "pass", out, sizeof(out)) == 2);  /* encoded key */
    CHECK(field("a+b=1", "a b", out, sizeof(out)) == 1);
    CHECK(field("k=a=b", "k", out, sizeof(out)) == 3 && memcmp(out, "a=b", 3) == 0);
    CHECK(field("", "k", out, sizeof(out)) == 0);
    CHECK(field("k=12345", "k", out, 4) == -1);               /* too long */
    CHECK(field("k=1234", "k", out, 4) == 4);
    for (i = 0; i < sizeof(bad_bodies) / sizeof(bad_bodies[0]); ++i)
        CHECK(field(bad_bodies[i], "pass", out, sizeof(out)) == -1);
    CHECK(gw_form_field(NULL, 0, "k", out, 4) == -1);
    CHECK(gw_form_field("k=1", 3, NULL, out, 4) == -1);
    CHECK(gw_form_field("k=1", 3, "k", NULL, 4) == -1);
}

static int multipart(const char *body, const char *key, uint8_t *out, size_t cap)
{
    struct gw_http_req req;

    memset(&req, 0, sizeof(req));
    req.form = GW_HTTP_FORM_MULTIPART;
    req.body = body;
    req.body_len = strlen(body);
    req.boundary = "XyZ";
    req.boundary_len = 3;
    return gw_multipart_field(&req, key, out, cap);
}

static void multipart_fields(void)
{
    static const char body[] =
        "--XyZ\r\nContent-Disposition: form-data; name=\"ssid\"\r\n\r\nHome --XyZ net\r\n"
        "--XyZ\r\ncontent-disposition: form-data; name=pass\r\nX-Other: 1\r\n\r\n" CANARY "\r\n"
        "--XyZ\r\nContent-Disposition: form-data; name=\"empty\"\r\n\r\n\r\n"
        "--XyZ--\r\n";
    static const char *const bad[] = {
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\n\r\nx\r\n",           /* no end */
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\n\r\nx\r\n--XyZ--junk",
        "--XyZ\r\nContent-Disposition: form-data; name=pass; filename=a\r\n\r\nx\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data\r\n\r\nx\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: attachment; name=pass\r\n\r\nx\r\n--XyZ--",
        "--XyZ\r\nX: 1\r\n\r\nx\r\n--XyZ--",                                         /* no name */
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\n\r\nx\r\n"
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\n\r\ny\r\n--XyZ--",  /* duplicate */
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\nbroken\r\n\r\nx\r\n--XyZ--",
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\n",
    };
    static const char nul_body[] =
        "--XyZ\r\nContent-Disposition: form-data; name=pass\r\n\r\na\0b\r\n--XyZ--";
    uint8_t out[64];
    struct gw_http_req req;
    size_t i;

    CHECK(multipart(body, "ssid", out, sizeof(out)) == 14 && memcmp(out, "Home --XyZ net", 14) == 0);
    CHECK(multipart(body, "pass", out, sizeof(out)) == (int)strlen(CANARY));
    CHECK(multipart(body, "empty", out, sizeof(out)) == 0);
    CHECK(multipart(body, "none", out, sizeof(out)) == 0);
    CHECK(multipart(body, "pass", out, 4) == -1);
    CHECK(multipart("--XyZ--", "pass", out, sizeof(out)) == 0);
    CHECK(multipart("--XyZ--\r\n", "pass", out, sizeof(out)) == 0);
    for (i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        CHECK(multipart(bad[i], "pass", out, sizeof(out)) == -1);
    /* NUL inside a part */
    memset(&req, 0, sizeof(req));
    req.form = GW_HTTP_FORM_MULTIPART;
    req.body = nul_body;
    req.body_len = sizeof(nul_body) - 1;
    req.boundary = "XyZ";
    req.boundary_len = 3;
    CHECK(req.body[req.body_len - 1] == '-');
    CHECK(gw_multipart_field(&req, "pass", out, sizeof(out)) == -1);
    req.form = GW_HTTP_FORM_URLENCODED;
    CHECK(gw_multipart_field(&req, "pass", out, sizeof(out)) == -1);
    CHECK(gw_multipart_field(NULL, "pass", out, sizeof(out)) == -1);
    /* End to end: header parse feeds the multipart reader. */
    {
        static const char raw[] =
            "POST /save HTTP/1.1\r\n" HOST "Content-Type: multipart/form-data; boundary=XyZ\r\n"
            "Content-Length: 59\r\n\r\n"
            "--XyZ\r\nContent-Disposition: form-data; name=n\r\n\r\n3\r\n--XyZ--";
        CHECK(parse(raw, &req) == 0 && req.form == GW_HTTP_FORM_MULTIPART);
        CHECK(gw_multipart_field(&req, "n", out, sizeof(out)) == 1 && out[0] == '3');
    }
}

/* ------------------------------------------------------------ escaping */

static size_t esc(const char *in, size_t len, char *out, size_t cap)
{
    return gw_html_escape((const uint8_t *)in, len, out, cap);
}

static void html_escape(void)
{
    static const struct { const char *in; size_t len; const char *out; } cases[] = {
        { "plain", 5, "plain" },
        { "&<>\"'", 5, "&amp;&lt;&gt;&quot;&#39;" },
        { "a\0b", 3, "a\\x00b" },
        { "\x01\x1f\x7f", 3, "\\x01\\x1F\\x7F" },
        { "Se\xc3\xb1" "al", 6, "Se\xc3\xb1" "al" },               /* valid UTF-8 */
        { "\xe2\x82\xac", 3, "\xe2\x82\xac" },                     /* euro sign */
        { "\xf0\x9f\x93\xb6", 4, "\xf0\x9f\x93\xb6" },             /* emoji */
        { "\xc3", 1, "\\xC3" },                                   /* truncated */
        { "\xe2\x82", 2, "\\xE2\\x82" },
        { "\xc0\x80", 2, "\\xC0\\x80" },                           /* overlong NUL */
        { "\xc1\xbf", 2, "\\xC1\\xBF" },
        { "\xe0\x80\xaf", 3, "\\xE0\\x80\\xAF" },                  /* overlong */
        { "\xed\xa0\x80", 3, "\\xED\\xA0\\x80" },                  /* surrogate */
        { "\xf4\x90\x80\x80", 4, "\\xF4\\x90\\x80\\x80" },         /* > U+10FFFF */
        { "\xf5\x80\x80\x80", 4, "\\xF5\\x80\\x80\\x80" },
        { "\xff\xfe", 2, "\\xFF\\xFE" },
        { "\xc3<", 2, "\\xC3&lt;" },                               /* lead + ASCII */
        { "\xe2\x82<", 3, "\\xE2\\x82&lt;" },
    };
    char out[256];
    size_t i;

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        size_t n = esc(cases[i].in, cases[i].len, out, sizeof(out));

        CHECK(n == strlen(cases[i].out) && strcmp(out, cases[i].out) == 0);
        CHECK(esc(cases[i].in, cases[i].len, NULL, 0) == n);
    }
    /* Truncation stops at an entity/sequence boundary and stays terminated. */
    CHECK(esc("a&b", 3, out, 2) == 7 && strcmp(out, "a") == 0);
    CHECK(esc("a&b", 3, out, 6) == 7 && strcmp(out, "a") == 0);
    CHECK(esc("a&b", 3, out, 7) == 7 && strcmp(out, "a&amp;") == 0);
    CHECK(esc("a&b", 3, out, 8) == 7 && strcmp(out, "a&amp;b") == 0);
    CHECK(esc("\xe2\x82\xac" "x", 4, out, 3) == 4 && strcmp(out, "") == 0);
    CHECK(esc("x", 1, out, 1) == 1 && out[0] == 0);
    out[0] = 'z';
    CHECK(esc("x", 1, out, 0) == 1 && out[0] == 'z');
    CHECK(gw_html_escape(NULL, 5, out, sizeof(out)) == 0 && out[0] == 0);
}

/* ----------------------------------------------------------- rendering */

struct sink {
    char buf[8192];
    size_t len;
    int fail_after;  /* fail the n-th emit call when > 0 */
    int calls;
};

static int sink_emit(void *ctx, const char *p, size_t n)
{
    struct sink *s = ctx;

    if (s->fail_after && ++s->calls >= s->fail_after)
        return -1;
    assert(s->len + n < sizeof(s->buf));
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = 0;
    return 0;
}

static struct gw_scan_entry nets[GW_HTTP_MAX_NETWORKS + 1];

static void worst_networks(void)
{
    size_t i;

    for (i = 0; i < sizeof(nets) / sizeof(nets[0]); ++i) {
        memset(nets[i].ssid, '"', sizeof(nets[i].ssid));  /* 6 bytes escaped each */
        nets[i].ssid_len = 32;
        nets[i].security = GW_SEC_WPA2_AES;
        nets[i].rssi = -40;
        nets[i].band_5ghz = 1;
        nets[i].channel = 165;
    }
}

static int render_main(struct sink *s, const struct gw_view *v)
{
    memset(s, 0, sizeof(*s));
    return gw_render_main(sink_emit, s, v);
}

static int render_wait(struct sink *s, const struct gw_view *v)
{
    memset(s, 0, sizeof(*s));
    return gw_render_wait(sink_emit, s, v);
}

static size_t whole_response(const struct sink *s, int body)
{
    char head[GW_HTTP_MAX_HEAD + 1];
    int h = gw_render_head(head, sizeof(head), 200, "text/html; charset=utf-8", (size_t)body, NULL);

    assert(body >= 0 && (size_t)body == s->len);
    assert(h > 0);
    return (size_t)h + (size_t)body;
}

static void contains_no_secret(const char *text, size_t len)
{
    static const char *const secrets[] = { CANARY, GW_PROV_AP_PASSWORD };
    size_t i, j;

    for (i = 0; i < sizeof(secrets) / sizeof(secrets[0]); ++i) {
        size_t n = strlen(secrets[i]);

        for (j = 0; j + n <= len; ++j)
            CHECK(memcmp(text + j, secrets[i], n) != 0);
    }
}

static size_t worst_main, worst_response;

static void budgets(void)
{
    struct gw_view v;
    struct sink s;
    int n, counted;
    size_t i;
    enum gw_prov_state st;
    static const uint8_t trial[32] = "\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"\"";
    char json[GW_HTTP_MAX_STATUS + 8];

    worst_networks();
    memset(&v, 0, sizeof(v));
    v.state = GWP_AP_FALLBACK;
    v.reason = 4;
    v.ip_be = 0xffffffffu;
    v.lock_seconds = 4000000000u;
    v.close_seconds = 4000000000u;
    v.generation = 4000000000u;
    v.networks = nets;
    v.network_count = GW_HTTP_MAX_NETWORKS;
    v.trial_ssid = trial;
    v.trial_ssid_len = 32;
    v.ap_ssid = GW_PROV_AP_SSID_PREFIX "ABCD";

    /* Main page: 16 worst-case networks stay within 3 KiB, response 4 KiB. */
    n = render_main(&s, &v);
    CHECK(n > 0 && (size_t)n == s.len && s.len <= GW_HTTP_MAX_MAIN);
    counted = gw_render_main(NULL, NULL, &v);
    CHECK(counted == n);
    worst_main = s.len;
    CHECK(whole_response(&s, n) <= GW_HTTP_MAX_RESPONSE);
    worst_response = whole_response(&s, n);
    CHECK(strstr(s.buf, GW_BOARD_ID " " GW_PROV_FW_VERSION) != NULL);
    CHECK(strstr(s.buf, "name=pass maxlength=64 autocomplete=off>") != NULL);
    CHECK(strstr(s.buf, "type=password") != NULL);
    CHECK(strstr(s.buf, "value=15") != NULL && strstr(s.buf, "value=16") == NULL);
    CHECK(strstr(s.buf, "name=g value=4000000000>") != NULL);
    contains_no_secret(s.buf, s.len);
    /* Each SSID cell is capped at 59 bytes, "..." when truncated. */
    CHECK(strstr(s.buf, ">&quot;&quot;&quot;&quot;&quot;&quot;&quot;&quot;&quot;..."
                        " (4/4 lock 5G ch165)") != NULL);
    /* Over the network limit or malformed: refused. */
    v.network_count = GW_HTTP_MAX_NETWORKS + 1;
    CHECK(render_main(&s, &v) == -1);
    v.network_count = 1;
    nets[0].ssid_len = 33;
    CHECK(render_main(&s, &v) == -1);
    nets[0].ssid_len = 32;
    v.networks = NULL;
    CHECK(render_main(&s, &v) == -1);
    CHECK(gw_render_main(sink_emit, &s, NULL) == -1);
    v.networks = nets;
    v.network_count = 0;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, "value=manual checked") != NULL);
    /* A failing emitter aborts the render. */
    memset(&s, 0, sizeof(s));
    s.fail_after = 3;
    CHECK(gw_render_main(sink_emit, &s, &v) == -1);

    /* Wait page in every state with worst-case values. */
    v.network_count = GW_HTTP_MAX_NETWORKS;
    for (st = GWP_BOOT; st <= GWP_REBOOT; st = (enum gw_prov_state)(st + 1)) {
        for (i = 0; i <= 6; ++i) {
            v.state = st;
            v.reason = (uint32_t)i;
            n = render_wait(&s, &v);
            CHECK(n > 0 && (size_t)n == s.len);
            CHECK(whole_response(&s, n) <= GW_HTTP_MAX_RESPONSE);
            CHECK(gw_render_wait(NULL, NULL, &v) == n);
            contains_no_secret(s.buf, s.len);
            CHECK((strstr(s.buf, "http-equiv=refresh") != NULL) ==
                  (st == GWP_TRIAL_JOIN || st == GWP_COMMIT_WAIT));
        }
    }
    v.state = GWP_TRIAL_JOIN;
    CHECK(render_wait(&s, &v) > 0);
    CHECK(strstr(s.buf, "rejoin " GW_PROV_AP_SSID_PREFIX "ABCD.") != NULL);
    v.ap_ssid = NULL;
    CHECK(render_wait(&s, &v) > 0 && strstr(s.buf, "XXXX") != NULL);
    v.ap_ssid = "<b>&";
    CHECK(render_wait(&s, &v) > 0 && strstr(s.buf, "&lt;b&gt;&amp;") != NULL);
    v.state = GWP_COMMIT_WAIT;
    {
        uint8_t o[4] = { 192, 0, 2, 10 };
        memcpy(&v.ip_be, o, 4);
    }
    v.close_seconds = 45;
    CHECK(render_wait(&s, &v) > 0);
    CHECK(strstr(s.buf, "<b>192.0.2.10</b>") != NULL);
    CHECK(strstr(s.buf, "tcp://192.0.2.10:80") != NULL && strstr(s.buf, "in 45 s") != NULL);
    v.trial_ssid_len = 33;
    CHECK(render_wait(&s, &v) == -1);
    v.trial_ssid_len = 1;
    v.trial_ssid = NULL;
    CHECK(render_wait(&s, &v) == -1);

    /* Status JSON <= 160 bytes, exact format, bounded by cap. */
    memset(&v, 0, sizeof(v));
    v.state = GWP_AP_SETUP;
    CHECK(gw_render_status_json(json, sizeof(json), &v) == 55);
    CHECK(strcmp(json, "{\"state\":\"ap_setup\",\"reason\":0,\"ip\":\"0.0.0.0\",\"lock\":0}") == 0);
    v.state = GWP_COMMIT_WAIT;
    v.reason = UINT32_MAX;
    v.ip_be = UINT32_MAX;
    v.lock_seconds = UINT32_MAX;
    n = gw_render_status_json(json, sizeof(json), &v);
    CHECK(n > 0 && (size_t)n <= GW_HTTP_MAX_STATUS && strlen(json) == (size_t)n);
    contains_no_secret(json, (size_t)n);
    CHECK(gw_render_status_json(json, (size_t)n + 1, &v) == n);
    CHECK(gw_render_status_json(json, (size_t)n, &v) == -1 && json[0] == 0);
    v.state = (enum gw_prov_state)99;
    CHECK(gw_render_status_json(json, sizeof(json), &v) > 0 && strstr(json, "unknown") != NULL);
    CHECK(gw_render_status_json(NULL, 10, &v) == -1 && gw_render_status_json(json, 0, &v) == -1);
    CHECK(gw_render_status_json(json, sizeof(json), NULL) == -1);
}

static void hostile_ssids(void)
{
    static const char *const hostile[] = {
        "\"><script>alert(1)</script>", "'onmouseover='x", "</label><form action=//x>",
        "&lt;b&gt;", "\x1b[31m\r\n\t", "<!--", "]]><svg/onload=1>",
    };
    struct gw_scan_entry list[2];
    struct gw_view v;
    struct sink s;
    size_t i;

    memset(&v, 0, sizeof(v));
    memset(list, 0, sizeof(list));
    v.state = GWP_AP_SETUP;
    v.networks = list;
    v.network_count = 2;
    for (i = 0; i < sizeof(hostile) / sizeof(hostile[0]); ++i) {
        size_t n = strlen(hostile[i]);

        memcpy(list[0].ssid, hostile[i], n);
        list[0].ssid_len = (uint8_t)n;
        list[1].ssid_len = 32;
        memset(list[1].ssid, 0, 32);           /* hidden / NUL SSID */
        CHECK(render_main(&s, &v) > 0);
        CHECK(strstr(s.buf, "<script") == NULL && strstr(s.buf, "<svg") == NULL);
        CHECK(strstr(s.buf, "<form action=//") == NULL && strstr(s.buf, "<!--") == NULL);
        CHECK(strstr(s.buf, "'onmouseover") == NULL && strchr(s.buf, '\x1b') == NULL);
        CHECK(strstr(s.buf, "\\x00\\x00\\x00") != NULL);
        v.trial_ssid = list[0].ssid;
        v.trial_ssid_len = n;
        v.state = GWP_TRIAL_JOIN;
        CHECK(render_wait(&s, &v) > 0);
        CHECK(strstr(s.buf, "<script") == NULL && strstr(s.buf, "<svg") == NULL);
        CHECK(strchr(s.buf, '\r') == NULL && strchr(s.buf, '\x1b') == NULL);
        v.state = GWP_AP_SETUP;
    }
    /* The open-network marker and 5 GHz/channel decorations. */
    list[0].security = GW_SEC_OPEN;
    list[0].rssi = -90;
    list[0].band_5ghz = 0;
    list[0].channel = 0;
    memcpy(list[0].ssid, "Cafe", 4);
    list[0].ssid_len = 4;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, ">Cafe (1/4)</label>") != NULL);
    list[0].rssi = -55;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, "Cafe (4/4)") != NULL);
    list[0].rssi = -56;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, "Cafe (3/4)") != NULL);
    list[0].rssi = -67;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, "Cafe (3/4)") != NULL);
    list[0].rssi = -78;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, "Cafe (2/4)") != NULL);
    list[0].rssi = -79;
    CHECK(render_main(&s, &v) > 0 && strstr(s.buf, "Cafe (1/4)") != NULL);
}

static void heads_and_ssid(void)
{
    char head[GW_HTTP_MAX_HEAD + 1];
    char ssid[33];
    static const uint8_t mac[6] = { 0x00, 0xe0, 0x4c, 0x12, 0xab, 0x0f };
    int n;

    n = gw_render_head(head, sizeof(head), 200, "application/json", 53, NULL);
    CHECK(n > 0 && (size_t)n == strlen(head));
    CHECK(strcmp(head, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 53\r\n"
                       "Cache-Control: no-store\r\nConnection: close\r\n\r\n") == 0);
    n = gw_render_head(head, sizeof(head), 302, "text/html", 0, "http://" GW_PROV_AP_HOST "/");
    CHECK(n > 0 && strstr(head, "302 Found\r\n") && strstr(head, "\r\nLocation: http://192.168.43.1/\r\n"));
    CHECK(gw_render_head(head, sizeof(head), 303, "text/html", 0, "/") > 0);
    CHECK(gw_render_head(head, sizeof(head), 409, "text/html", 10, NULL) > 0 &&
          strstr(head, "409 Conflict") != NULL);
    CHECK(gw_render_head(head, sizeof(head), 302, "text/html", 0, NULL) == -1);
    CHECK(gw_render_head(head, sizeof(head), 200, "text/html", 0, "/") == -1);
    CHECK(gw_render_head(head, sizeof(head), 201, "text/html", 0, NULL) == -1);
    CHECK(gw_render_head(head, sizeof(head), 302, "text/html", 0, "/\r\nSet-Cookie: a") == -1);
    CHECK(gw_render_head(head, sizeof(head), 200, "text/html\r\nX: y", 0, NULL) == -1);
    CHECK(gw_render_head(head, sizeof(head), 200, "text/html", GW_HTTP_MAX_RESPONSE, NULL) == -1);
    CHECK(gw_render_head(head, sizeof(head), 200, "text/html", GW_HTTP_MAX_RESPONSE + 1, NULL) == -1);
    /* Head + body may total exactly 4096 bytes, not one more. */
    n = gw_render_head(head, sizeof(head), 200, "text/html", 0, NULL);
    {
        size_t body = GW_HTTP_MAX_RESPONSE - ((size_t)n - 1 + 4);   /* 4-digit length */

        CHECK(gw_render_head(head, sizeof(head), 200, "text/html", body, NULL) == n + 3);
        CHECK(gw_render_head(head, sizeof(head), 200, "text/html", body + 1, NULL) == -1);
    }
    CHECK(gw_render_head(head, 10, 200, "text/html", 0, NULL) == -1 && head[0] == 0);
    CHECK(gw_render_head(NULL, 10, 200, "text/html", 0, NULL) == -1);

    /* Setup AP name: prefix + last two MAC bytes, upper-case hex. */
    CHECK(gw_prov_ap_ssid(mac, ssid, sizeof(ssid)) == (int)strlen(GW_PROV_AP_SSID_PREFIX) + 4);
    CHECK(strcmp(ssid, "SmartGateway-AB0F") == 0 && strlen(ssid) <= 32);
    CHECK(gw_prov_ap_ssid(mac, ssid, strlen(GW_PROV_AP_SSID_PREFIX) + 5) > 0);
    CHECK(gw_prov_ap_ssid(mac, ssid, strlen(GW_PROV_AP_SSID_PREFIX) + 4) == -1);
    CHECK(gw_prov_ap_ssid(NULL, ssid, sizeof(ssid)) == -1);
    CHECK(gw_prov_ap_ssid(mac, NULL, sizeof(ssid)) == -1);
}

/* The submitted password must never reach any rendered output. */
static void canary(void)
{
    static const char body[] = "n=manual&ssid=Home&sec=WPA2&pass=Ca%6Eary-pw-7Q%21x";
    char buf[512];
    struct gw_http_req req;
    struct gw_view v;
    struct sink s;
    uint8_t ssid[33], pass[65];
    char json[GW_HTTP_MAX_STATUS + 1], head[GW_HTTP_MAX_HEAD + 1];
    int sl, pl, n;
    enum gw_prov_state st;
    size_t len;

    /* Build "...&pass=<CANARY percent-encoded as Ca%6Eary-pw-7Q%21x>". */
    len = (size_t)snprintf(buf, sizeof(buf),
                           "POST /save HTTP/1.1\r\n" HOST
                           "Content-Type: application/x-www-form-urlencoded\r\n"
                           "Content-Length: %u\r\n\r\n%s",
                           (unsigned)strlen(body), body);
    CHECK(gw_http_parse(buf, len, &req) == 0 && req.route == GW_HTTP_SAVE);
    CHECK(req.form == GW_HTTP_FORM_URLENCODED);
    sl = gw_form_field(req.body, req.body_len, "ssid", ssid, 32);
    pl = gw_form_field(req.body, req.body_len, "pass", pass, 64);
    CHECK(sl == 4 && pl == (int)strlen(CANARY) && memcmp(pass, CANARY, (size_t)pl) == 0);

    worst_networks();
    memcpy(nets[0].ssid, "Home", 4);
    nets[0].ssid_len = 4;
    memset(&v, 0, sizeof(v));
    v.networks = nets;
    v.network_count = 3;
    v.trial_ssid = ssid;
    v.trial_ssid_len = (size_t)sl;
    v.ap_ssid = GW_PROV_AP_SSID_PREFIX "0001";
    for (st = GWP_BOOT; st <= GWP_REBOOT; st = (enum gw_prov_state)(st + 1)) {
        v.state = st;
        v.reason = (uint32_t)st % 6;
        v.lock_seconds = 12;
        n = render_main(&s, &v);
        CHECK(n > 0);
        contains_no_secret(s.buf, s.len);
        n = render_wait(&s, &v);
        CHECK(n > 0);
        contains_no_secret(s.buf, s.len);
        n = gw_render_status_json(json, sizeof(json), &v);
        CHECK(n > 0);
        contains_no_secret(json, (size_t)n);
        n = gw_render_head(head, sizeof(head), 200, "text/html; charset=utf-8", s.len, NULL);
        CHECK(n > 0);
        contains_no_secret(head, (size_t)n);
    }
    /* Nothing on the page pre-fills a password or names the AP password. */
    CHECK(render_main(&s, &v) > 0);
    CHECK(strstr(s.buf, "value=" CANARY) == NULL);
    CHECK(strstr(s.buf, "name=pass value") == NULL);
    /* Self-test of the detector. */
    {
        static const char leak[] = "x" GW_PROV_AP_PASSWORD "y";
        size_t j, m = strlen(GW_PROV_AP_PASSWORD), found = 0;

        for (j = 0; j + m <= sizeof(leak) - 1; ++j)
            found += memcmp(leak + j, GW_PROV_AP_PASSWORD, m) == 0;
        CHECK(found == 1);
    }
}

int main(void)
{
    request_line();
    headers();
    content_length();
    split_reads();
    size_limits();
    size_limits_fixup();
    url_decode();
    form_fields();
    multipart_fields();
    html_escape();
    budgets();
    hostile_ssids();
    heads_and_ssid();
    canary();
    printf("http: 14 groups, %u checks; main page worst %zu B (limit %u), "
           "response worst %zu B (limit %u)\n",
           checks, worst_main, GW_HTTP_MAX_MAIN, worst_response, GW_HTTP_MAX_RESPONSE);
    return 0;
}
