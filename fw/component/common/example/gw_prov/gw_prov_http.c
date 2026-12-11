#include "gw_prov_http.h"
#include "gw_prov_config.h"
#include "gw_secure.h"

#include <string.h>

static int span_eq(const char *p, size_t n, const char *s)
{
    size_t len = strlen(s);

    return n == len && memcmp(p, s, len) == 0;
}

static unsigned char ascii_lower(unsigned char c)
{
    return c >= 'A' && c <= 'Z' ? (unsigned char)(c + ('a' - 'A')) : c;
}

static int span_cieq(const char *p, size_t n, const char *s)
{
    size_t i;

    if (n != strlen(s))
        return 0;
    for (i = 0; i < n; ++i) {
        if (ascii_lower((unsigned char)p[i]) != (unsigned char)s[i])
            return 0;
    }
    return 1;
}

static const char *find_pair(const char *p, const char *end, char a, char b)
{
    while (end - p >= 2) {
        if (p[0] == a && p[1] == b)
            return p;
        ++p;
    }
    return NULL;
}

static int is_token(unsigned char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z') || (c != 0 && strchr("!#$%&'*+-.^`_|~", c) != NULL);
}

static int is_whitespace(char c)
{
    return c == ' ' || c == '\t';
}

static int split_header(const char *p, const char *end, const char **name_end,
                        const char **value, const char **value_end)
{
    const char *colon = p;

    while (colon < end && is_token((unsigned char)*colon))
        ++colon;
    if (colon == p || colon == end || *colon != ':')
        return 0;
    *name_end = colon;
    p = colon + 1;
    while (p < end && is_whitespace(*p))
        ++p;
    *value = p;
    while (end > p && is_whitespace(end[-1]))
        --end;
    *value_end = end;
    while (p < end) {
        unsigned char c = (unsigned char)*p++;

        if ((c < 32 && c != '\t') || c == 127)
            return 0;
    }
    return 1;
}

static int read_length(const char *p, const char *end, size_t *length)
{
    size_t n = 0;

    if (p == end)
        return 0;
    for (; p < end; ++p) {
        if (*p < '0' || *p > '9')
            return 0;
        n = n * 10u + (size_t)(*p - '0');
        if (n > GW_HTTP_MAX_BODY)
            return 0;
    }
    *length = n;
    return 1;
}

static const char *skip_whitespace(const char *p, const char *end)
{
    while (p < end && is_whitespace(*p))
        ++p;
    return p;
}

/* Parses a token or quoted parameter, disallowing escapes in boundary/name. */
static const char *parameter(const char *p, const char *end,
                              const char **name, size_t *namelen,
                              const char **value, size_t *valuelen)
{
    const char *start;

    if (p == end || *p != ';')
        return NULL;
    p = skip_whitespace(p + 1, end);
    start = p;
    while (p < end && is_token((unsigned char)*p))
        ++p;
    *name = start;
    *namelen = (size_t)(p - start);
    p = skip_whitespace(p, end);
    if (!*namelen || p == end || *p != '=')
        return NULL;
    p = skip_whitespace(p + 1, end);

    if (p < end && *p == '"') {
        start = ++p;
        while (p < end && *p != '"') {
            if ((unsigned char)*p < 32 || (unsigned char)*p >= 127 || *p == '\\')
                return NULL;
            ++p;
        }
        if (p == end)
            return NULL;
        *valuelen = (size_t)(p - start);
        ++p;
    } else {
        start = p;
        while (p < end && is_token((unsigned char)*p))
            ++p;
        *valuelen = (size_t)(p - start);
        if (!*valuelen)
            return NULL;
    }
    *value = start;
    return skip_whitespace(p, end);
}

static int content_type(const char *p, const char *end, struct gw_http_req *req)
{
    const char *semi = memchr(p, ';', (size_t)(end - p));
    const char *type_end = semi ? semi : end;

    while (type_end > p && is_whitespace(type_end[-1]))
        --type_end;
    if (span_cieq(p, (size_t)(type_end - p), "application/x-www-form-urlencoded")) {
        req->form = GW_HTTP_FORM_URLENCODED;
        return 1;
    }
    if (!span_cieq(p, (size_t)(type_end - p), "multipart/form-data")) {
        req->form = GW_HTTP_FORM_OTHER;
        return 1;
    }

    req->form = GW_HTTP_FORM_MULTIPART;
    for (p = semi; p && p < end;) {
        const char *name, *value;
        size_t namelen, valuelen;

        p = parameter(p, end, &name, &namelen, &value, &valuelen);
        if (!p)
            return 0;
        if (span_cieq(name, namelen, "boundary")) {
            if (req->boundary || !valuelen || valuelen > 70 || value[valuelen - 1] == ' ')
                return 0;
            req->boundary = value;
            req->boundary_len = valuelen;
        }
    }
    return req->boundary != NULL;
}

static enum gw_http_route route_for(enum gw_http_method method, const char *path, size_t len)
{
    if (method == GW_HTTP_GET) {
        if (span_eq(path, len, "/"))
            return GW_HTTP_MAIN;
        if (span_eq(path, len, "/wait"))
            return GW_HTTP_WAIT;
        if (span_eq(path, len, "/status"))
            return GW_HTTP_STATUS;
    } else {
        if (span_eq(path, len, "/save"))
            return GW_HTTP_SAVE;
        if (span_eq(path, len, "/scan"))
            return GW_HTTP_SCAN;
        if (span_eq(path, len, "/finish"))
            return GW_HTTP_FINISH;
    }
    return GW_HTTP_REDIRECT;
}

int gw_http_parse(const char *buf, size_t len, struct gw_http_req *req)
{
    struct gw_http_req parsed = { .form = GW_HTTP_FORM_OTHER };
    const char *end, *line_end, *path, *path_end, *p, *name_end, *value, *value_end;
    size_t body_len = 0;
    int host = 0, have_length = 0, have_type = 0;
    int incomplete = len == GW_HTTP_MAX_REQUEST ? -1 : 1;

    if (!buf || !req || len > GW_HTTP_MAX_REQUEST)
        return -1;
    memset(req, 0, sizeof(*req));
    end = buf + len;

    line_end = find_pair(buf, end, '\r', '\n');
    if (!line_end)
        return incomplete;
    if (line_end - buf >= 4 && memcmp(buf, "GET ", 4) == 0) {
        parsed.method = GW_HTTP_GET;
        path = buf + 4;
    } else if (line_end - buf >= 5 && memcmp(buf, "POST ", 5) == 0) {
        parsed.method = GW_HTTP_POST;
        path = buf + 5;
    } else {
        return -1;
    }
    path_end = memchr(path, ' ', (size_t)(line_end - path));
    if (!path_end || path_end == path || *path != '/' ||
        (!span_eq(path_end + 1, (size_t)(line_end - path_end - 1), "HTTP/1.1") &&
         !span_eq(path_end + 1, (size_t)(line_end - path_end - 1), "HTTP/1.0")))
        return -1;
    for (p = path; p < path_end; ++p) {
        unsigned char c = (unsigned char)*p;

        if (c <= 32 || c >= 127 || c == '#' || c == '\\')
            return -1;
    }
    parsed.route = route_for(parsed.method, path, (size_t)(path_end - path));

    p = line_end + 2;
    for (;;) {
        line_end = find_pair(p, end, '\r', '\n');
        if (!line_end)
            return incomplete;
        if (p == line_end)
            break;
        if (!split_header(p, line_end, &name_end, &value, &value_end))
            return -1;
        if (span_cieq(p, (size_t)(name_end - p), "content-length")) {
            if (have_length || !read_length(value, value_end, &body_len))
                return -1;
            have_length = 1;
        } else if (span_cieq(p, (size_t)(name_end - p), "host")) {
            if (host || value == value_end)
                return -1;
            host = span_eq(value, (size_t)(value_end - value), GW_PROV_AP_HOST) ||
                   span_eq(value, (size_t)(value_end - value), GW_PROV_AP_HOST ":80") ? 1 : -1;
        } else if (span_cieq(p, (size_t)(name_end - p), "transfer-encoding") ||
                   span_cieq(p, (size_t)(name_end - p), "expect")) {
            return -1;
        } else if (span_cieq(p, (size_t)(name_end - p), "content-type")) {
            if (have_type || !content_type(value, value_end, &parsed))
                return -1;
            have_type = 1;
        }
        p = line_end + 2;
    }

    parsed.body = line_end + 2;
    parsed.body_len = body_len;
    if ((parsed.method == GW_HTTP_POST && !have_length) ||
        (parsed.method == GW_HTTP_GET && body_len) ||
        body_len > GW_HTTP_MAX_REQUEST - (size_t)(parsed.body - buf))
        return -1;
    if ((size_t)(end - parsed.body) < body_len)
        return incomplete;
    if ((size_t)(end - parsed.body) != body_len)
        return -1;
    if (host != 1)
        parsed.route = GW_HTTP_REDIRECT;
    *req = parsed;
    return 0;
}

static int hex(unsigned char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    c = ascii_lower(c);
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static int url_byte(const char **in, const char *end)
{
    unsigned char c = (unsigned char)*(*in)++;

    if (c == '+')
        return ' ';
    if (c == '%') {
        int upper, lower;

        if (end - *in < 2)
            return -1;
        upper = hex((unsigned char)(*in)[0]);
        lower = hex((unsigned char)(*in)[1]);
        if (upper < 0 || lower < 0)
            return -1;
        *in += 2;
        c = (unsigned char)((upper << 4) | lower);
    }
    return c ? c : -1;
}

int gw_url_decode(const char *in, size_t len, uint8_t *out, size_t cap)
{
    const char *p = in;
    size_t n = 0;

    if (!in || (!out && cap) || len > GW_HTTP_MAX_BODY)
        return -1;
    while ((size_t)(p - in) < len) {
        int c = url_byte(&p, in + len);

        if (c < 0 || n == cap) {
            gw_secure_zero(out, n);
            return -1;
        }
        out[n++] = (uint8_t)c;
    }
    return (int)n;
}

static int form_key(const char *p, const char *end, const char *key)
{
    int match = 1;

    if (p == end)
        return -1;
    while (p < end) {
        int c = url_byte(&p, end);

        if (c < 0)
            return -1;
        if (*key == 0 || c != (unsigned char)*key)
            match = 0;
        if (*key)
            ++key;
    }
    return match && *key == 0;
}

int gw_form_field(const char *body, size_t len, const char *key, uint8_t *out, size_t cap)
{
    const char *p, *end, *selected = NULL;
    size_t selected_len = 0;

    if (!body || !key || (!out && cap) || len > GW_HTTP_MAX_BODY)
        return -1;

    end = body + len;
    for (p = body; p < end;) {
        const char *sep = memchr(p, '&', (size_t)(end - p));
        const char *field_end = sep ? sep : end;
        const char *eq = memchr(p, '=', (size_t)(field_end - p));
        int matches;

        if (!eq)
            return -1;
        matches = form_key(p, eq, key);
        if (matches < 0)
            return -1;
        if (matches) {
            if (selected)
                return -1;
            selected = eq + 1;
            selected_len = (size_t)(field_end - selected);
        }
        for (p = eq + 1; p < field_end;) {
            if (url_byte(&p, field_end) < 0)
                return -1;
        }
        if (sep && sep + 1 == end)
            return -1;
        p = sep ? sep + 1 : end;
    }
    return selected ? gw_url_decode(selected, selected_len, out, cap) : 0;
}

static int disposition(const char *value, const char *end, const char *key)
{
    const char *p = memchr(value, ';', (size_t)(end - value));
    const char *type_end = p;
    int match = -1;

    if (!p)
        return -1;
    while (type_end > value && is_whitespace(type_end[-1]))
        --type_end;
    if (!span_cieq(value, (size_t)(type_end - value), "form-data"))
        return -1;

    while (p < end) {
        const char *name, *param_value;
        size_t namelen, valuelen;

        p = parameter(p, end, &name, &namelen, &param_value, &valuelen);
        if (!p)
            return -1;
        if (span_cieq(name, namelen, "name")) {
            if (match >= 0 || !valuelen)
                return -1;
            match = span_eq(param_value, valuelen, key);
        } else if (span_cieq(name, namelen, "filename") ||
                   span_cieq(name, namelen, "filename*")) {
            return -1;
        }
    }
    return match;
}

/* Return the delimiter suffix if this position is a complete boundary marker. */
static const char *boundary_suffix(const char *p, const char *end,
                                   const struct gw_http_req *req)
{
    const char *suffix;
    size_t n = req->boundary_len;

    if ((size_t)(end - p) < n + 4 || p[0] != '-' || p[1] != '-' ||
        memcmp(p + 2, req->boundary, n) != 0)
        return NULL;
    suffix = p + 2 + n;
    if ((suffix[0] == '\r' && suffix[1] == '\n') ||
        (suffix[0] == '-' && suffix[1] == '-'))
        return suffix;
    return NULL;
}

int gw_multipart_field(const struct gw_http_req *req, const char *key, uint8_t *out, size_t cap)
{
    const char *p, *end, *suffix, *selected = NULL;
    size_t selected_len = 0;

    if (!req || req->form != GW_HTTP_FORM_MULTIPART || !req->body || !req->boundary ||
        !req->boundary_len || req->boundary_len > 70 || req->body_len > GW_HTTP_MAX_BODY ||
        !key || (!out && cap))
        return -1;
    end = req->body + req->body_len;
    suffix = boundary_suffix(req->body, end, req);
    while (suffix && suffix[0] == '\r') {
        const char *line_end, *value_end, *name_end, *value, *data;
        int match = -1;

        p = suffix + 2;
        for (;;) {
            line_end = find_pair(p, end, '\r', '\n');
            if (!line_end)
                return -1;
            if (p == line_end)
                break;
            if (!split_header(p, line_end, &name_end, &value, &value_end))
                return -1;
            if (span_cieq(p, (size_t)(name_end - p), "content-disposition")) {
                if (match >= 0)
                    return -1;
                match = disposition(value, value_end, key);
                if (match < 0)
                    return -1;
            }
            p = line_end + 2;
        }
        if (match < 0)
            return -1;
        data = line_end + 2;
        p = data;
        do {
            p = find_pair(p, end, '\r', '\n');
            if (!p)
                return -1;
            suffix = boundary_suffix(p + 2, end, req);
            if (!suffix)
                ++p;
        } while (!suffix);

        if (memchr(data, 0, (size_t)(p - data)))
            return -1;
        if (match) {
            if (selected)
                return -1;
            selected = data;
            selected_len = (size_t)(p - data);
        }
    }
    if (!suffix || (end - suffix != 2 &&
        (end - suffix != 4 || suffix[2] != '\r' || suffix[3] != '\n')) ||
        selected_len > cap)
        return -1;
    if (selected_len)
        memcpy(out, selected, selected_len);
    return (int)selected_len;
}

static const char hex_digits[] = "01234567" "89ABCDEF";

/* Length of a well-formed UTF-8 sequence at in[0], or 0 (RFC 3629 table). */
static size_t utf8_sequence(const uint8_t *in, size_t len)
{
    uint8_t c = in[0];
    size_t n, i;
    uint8_t lo = 0x80, hi = 0xbf;

    if (c >= 0xc2 && c <= 0xdf)
        n = 2;
    else if (c >= 0xe0 && c <= 0xef)
        n = 3;
    else if (c >= 0xf0 && c <= 0xf4)
        n = 4;
    else
        return 0;
    if (c == 0xe0)
        lo = 0xa0;          /* overlong */
    else if (c == 0xed)
        hi = 0x9f;          /* UTF-16 surrogates */
    else if (c == 0xf0)
        lo = 0x90;          /* overlong */
    else if (c == 0xf4)
        hi = 0x8f;          /* above U+10FFFF */
    if (len < n || in[1] < lo || in[1] > hi)
        return 0;
    for (i = 2; i < n; ++i) {
        if (in[i] < 0x80 || in[i] > 0xbf)
            return 0;
    }
    return n;
}

static size_t html_byte(uint8_t c, char escaped[6])
{
    const char *entity;
    const char *digits = hex_digits;

    switch (c) {
    case '&': entity = "&amp;"; break;
    case '<': entity = "&lt;"; break;
    case '>': entity = "&gt;"; break;
    case '"': entity = "&quot;"; break;
    case '\'': entity = "&#39;"; break;
    default:
        if (c >= 32 && c < 127) {
            escaped[0] = (char)c;
            return 1;
        }
        /* Control bytes, NULs and bytes outside valid UTF-8 stay visible. */
        escaped[0] = '\\';
        escaped[1] = 'x';
        escaped[2] = digits[c >> 4];
        escaped[3] = digits[c & 15];
        return 4;
    }
    memcpy(escaped, entity, strlen(entity));
    return strlen(entity);
}

size_t gw_html_escape(const uint8_t *in, size_t len, char *out, size_t cap)
{
    size_t i, needed = 0, used = 0;

    if (!in)
        len = 0;
    for (i = 0; i < len;) {
        char escaped[6];
        size_t n = utf8_sequence(in + i, len - i);

        if (n) {
            /* Valid multi-byte UTF-8 passes through (the page is UTF-8). */
            memcpy(escaped, in + i, n);
            i += n;
        } else {
            n = html_byte(in[i++], escaped);
        }

        if (out && cap > used && cap - used > n && used == needed) {
            memcpy(out + used, escaped, n);
            used += n;
        }
        needed += n;
    }
    if (out && cap)
        out[used] = 0;
    return needed;
}

struct renderer {
    gw_emit_fn emit;
    void *ctx;
    size_t remaining, count;
    int failed;
};

static void emit_span(struct renderer *r, const char *p, size_t n)
{
    if (r->failed)
        return;
    if (n > r->remaining || (r->emit && r->emit(r->ctx, p, n))) {
        r->failed = 1;
        return;
    }
    r->remaining -= n;
    r->count += n;
}

static void emit_text(struct renderer *r, const char *s)
{
    emit_span(r, s, strlen(s));
}

static void emit_number(struct renderer *r, uint32_t value)
{
    char buffer[10];
    size_t pos = sizeof(buffer);

    do {
        buffer[--pos] = (char)('0' + value % 10);
        value /= 10;
    } while (value);
    emit_span(r, buffer + pos, sizeof(buffer) - pos);
}

static void emit_ip(struct renderer *r, uint32_t ip_be)
{
    uint8_t octets[4];
    size_t i;

    memcpy(octets, &ip_be, sizeof(octets));
    for (i = 0; i < sizeof(octets); ++i) {
        if (i)
            emit_text(r, ".");
        emit_number(r, octets[i]);
    }
}

static const char *state_name(enum gw_prov_state state)
{
    static const char *const names[] = {
        "boot", "sta_join", "online", "sta_retry", "ap_setup", "ap_fallback",
        "trial_join", "commit_wait", "reboot"
    };
    unsigned index = (unsigned)state;

    return index < sizeof(names) / sizeof(names[0]) ? names[index] : "unknown";
}

static const char *reason_name(uint32_t reason)
{
    switch (reason) {
    case 0: return "";
    case 1: return "Network not found";
    case 2: return "Connection failed";
    case 3: return "Wrong password";
    case 4: return "Authentication timed out";
    case 5: return "No IP address from DHCP";
    default: return "Setup failed";
    }
}

static void emit_status(struct renderer *r, const struct gw_view *v)
{
    emit_text(r, "<p>");
    emit_text(r, state_name(v->state));
    if (v->reason) {
        emit_text(r, " &middot; ");
        emit_text(r, reason_name(v->reason));
    }
    if (v->lock_seconds) {
        emit_text(r, " &middot; Try again in ");
        emit_number(r, v->lock_seconds);
        emit_text(r, " s");
    }
    emit_text(r, "</p>");
}

static void emit_ssid(struct renderer *r, const uint8_t *ssid, size_t len, size_t budget)
{
    char escaped[193];
    size_t needed = gw_html_escape(ssid, len, escaped, budget + 1);

    if (needed > budget) {
        gw_html_escape(ssid, len, escaped, budget - 2);
        emit_text(r, escaped);
        emit_text(r, "...");
    } else {
        emit_text(r, escaped);
    }
}

static void emit_network(struct renderer *r, const struct gw_scan_entry *net, size_t index)
{
    unsigned signal = net->rssi >= -55 ? 4 : net->rssi >= -67 ? 3 : net->rssi >= -78 ? 2 : 1;

    emit_text(r, "<label><input type=radio name=n value=");
    emit_number(r, (uint32_t)index);
    if (!index)
        emit_text(r, " checked");
    emit_text(r, ">");
    emit_ssid(r, net->ssid, net->ssid_len, 59);
    emit_text(r, " (");
    emit_number(r, signal);
    emit_text(r, "/4");
    if (net->security != GW_SEC_OPEN)
        emit_text(r, " lock");
    if (net->band_5ghz)
        emit_text(r, " 5G");
    if (net->channel) {
        emit_text(r, " ch");
        emit_number(r, net->channel);
    }
    emit_text(r, ")</label><br>");
}

static int rendered(const struct renderer *r)
{
    return r->failed ? -1 : (int)r->count;
}

int gw_render_main(gw_emit_fn emit, void *ctx, const struct gw_view *v)
{
    struct renderer r = { emit, ctx, GW_HTTP_MAX_MAIN, 0, 0 };
    size_t i;

    if (!v || v->network_count > GW_HTTP_MAX_NETWORKS ||
        (v->network_count && !v->networks))
        return -1;
    for (i = 0; i < v->network_count; ++i) {
        if (v->networks[i].ssid_len > sizeof(v->networks[i].ssid))
            return -1;
    }

    emit_text(&r, "<!doctype html><meta charset=utf-8>"
                  "<meta name=viewport content='width=device-width,initial-scale=1'>"
                  "<title>Zigbee gateway Wi-Fi</title><h1>Zigbee gateway Wi-Fi</h1><small>"
                  GW_BOARD_ID " " GW_PROV_FW_VERSION "</small>");
    emit_status(&r, v);
    emit_text(&r, "<form method=post action=/save><input type=hidden name=g value=");
    emit_number(&r, v->generation);
    emit_text(&r, ">");
    for (i = 0; i < v->network_count; ++i)
        emit_network(&r, &v->networks[i], i);
    emit_text(&r, "<label><input type=radio name=n value=manual");
    if (!v->network_count)
        emit_text(&r, " checked");
    emit_text(&r, ">Other network</label><br>"
                  "<label>SSID <input name=ssid maxlength=32></label> "
                  "<label>Security <select name=sec><option>Auto<option>WPA2"
                  "<option>WPA3<option>Open</select></label><br>"
                  "<label>Password <input type=password name=pass maxlength=64 autocomplete=off></label><br>"
                  "<button>Save and connect</button></form>"
                  "<form method=post action=/scan><button>Rescan</button></form>");
    return rendered(&r);
}

static void emit_ap_ssid(struct renderer *r, const struct gw_view *v)
{
    if (v->ap_ssid) {
        size_t n = strlen(v->ap_ssid);

        emit_ssid(r, (const uint8_t *)v->ap_ssid, n > 32 ? 32 : n, 192);
    } else {
        emit_text(r, "the " GW_PROV_AP_SSID_PREFIX "XXXX setup network");
    }
}

int gw_render_wait(gw_emit_fn emit, void *ctx, const struct gw_view *v)
{
    struct renderer r = { emit, ctx, GW_HTTP_MAX_RESPONSE - 256, 0, 0 };

    if (!v || v->trial_ssid_len > 32 || (v->trial_ssid_len && !v->trial_ssid))
        return -1;
    emit_text(&r, "<!doctype html><meta charset=utf-8>"
                  "<meta name=viewport content='width=device-width,initial-scale=1'>"
                  "<title>Wi-Fi connection</title>");
    if (v->state == GWP_TRIAL_JOIN || v->state == GWP_COMMIT_WAIT)
        emit_text(&r, "<meta http-equiv=refresh content=2>");
    if (v->state == GWP_TRIAL_JOIN) {
        emit_text(&r, "<p>Connecting");
        if (v->trial_ssid_len) {
            emit_text(&r, " to ");
            emit_ssid(&r, v->trial_ssid, v->trial_ssid_len, 192);
        }
        emit_text(&r, " (up to 60 s).</p><p>If this page stops, rejoin ");
        emit_ap_ssid(&r, v);
        emit_text(&r, ".</p>");
    } else if (v->state == GWP_COMMIT_WAIT) {
        emit_text(&r, "<p>Connected. Gateway IP <b>");
        emit_ip(&r, v->ip_be);
        emit_text(&r, "</b>. Zigbee2MQTT <code>tcp://");
        emit_ip(&r, v->ip_be);
        emit_text(&r, ":80</code>. Reserve this IP in your router.</p><p>The setup network closes in ");
        emit_number(&r, v->close_seconds);
        emit_text(&r, " s.</p><form method=post action=/finish><button>Finish</button></form>");
    } else {
        emit_status(&r, v);
        emit_text(&r, "<a href=/>Back to Wi-Fi setup</a>");
    }
    return rendered(&r);
}

struct string_sink {
    char *next;
};

static int string_emit(void *ctx, const char *p, size_t n)
{
    struct string_sink *sink = ctx;

    memcpy(sink->next, p, n);
    sink->next += n;
    return 0;
}

int gw_render_status_json(char *out, size_t cap, const struct gw_view *v)
{
    struct string_sink sink = { out };
    struct renderer r = { string_emit, &sink, 0, 0, 0 };

    if (!out || !cap || !v)
        return -1;
    r.remaining = cap > GW_HTTP_MAX_STATUS ? GW_HTTP_MAX_STATUS : cap - 1;
    emit_text(&r, "{\"state\":\"");
    emit_text(&r, state_name(v->state));
    emit_text(&r, "\",\"reason\":");
    emit_number(&r, v->reason);
    emit_text(&r, ",\"ip\":\"");
    emit_ip(&r, v->ip_be);
    emit_text(&r, "\",\"lock\":");
    emit_number(&r, v->lock_seconds);
    emit_text(&r, "}");
    if (r.failed)
        out[0] = 0;
    else
        *sink.next = 0;
    return rendered(&r);
}

static const char *status_text(unsigned status)
{
    switch (status) {
    case 200: return "200 OK";
    case 302: return "302 Found";
    case 303: return "303 See Other";
    case 400: return "400 Bad Request";
    case 409: return "409 Conflict";
    case 413: return "413 Content Too Large";
    case 415: return "415 Unsupported Media Type";
    case 429: return "429 Too Many Requests";
    case 503: return "503 Service Unavailable";
    default: return NULL;
    }
}

static int header_safe(const char *s)
{
    for (; *s; ++s) {
        if ((unsigned char)*s < 32 || (unsigned char)*s >= 127)
            return 0;
    }
    return 1;
}

int gw_render_head(char *out, size_t cap, unsigned status, const char *content_type,
                   size_t content_length, const char *location)
{
    struct string_sink sink = { out };
    struct renderer r = { string_emit, &sink, 0, 0, 0 };
    const char *line = status_text(status);
    int redirect = status == 302 || status == 303;

    if (!out || !cap || !line || !content_type || !header_safe(content_type) ||
        content_length > GW_HTTP_MAX_RESPONSE ||
        redirect != (location != NULL) || (location && !header_safe(location)))
        return -1;
    r.remaining = cap > GW_HTTP_MAX_HEAD ? GW_HTTP_MAX_HEAD : cap - 1;
    emit_text(&r, "HTTP/1.1 ");
    emit_text(&r, line);
    emit_text(&r, "\r\nContent-Type: ");
    emit_text(&r, content_type);
    emit_text(&r, "\r\nContent-Length: ");
    emit_number(&r, (uint32_t)content_length);
    if (location) {
        emit_text(&r, "\r\nLocation: ");
        emit_text(&r, location);
    }
    emit_text(&r, "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n");
    if (r.failed || r.count + content_length > GW_HTTP_MAX_RESPONSE) {
        out[0] = 0;
        return -1;
    }
    *sink.next = 0;
    return rendered(&r);
}

int gw_prov_ap_ssid(const uint8_t mac[6], char *out, size_t cap)
{
    static const char prefix[] = GW_PROV_AP_SSID_PREFIX;
    size_t n = sizeof(prefix) - 1;

    if (!mac || !out || cap < n + 5)
        return -1;
    memcpy(out, prefix, n);
    out[n] = hex_digits[mac[4] >> 4];
    out[n + 1] = hex_digits[mac[4] & 15];
    out[n + 2] = hex_digits[mac[5] >> 4];
    out[n + 3] = hex_digits[mac[5] & 15];
    out[n + 4] = 0;
    return (int)(n + 4);
}
