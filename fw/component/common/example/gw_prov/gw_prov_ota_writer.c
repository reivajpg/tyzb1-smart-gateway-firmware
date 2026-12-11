#include "gw_prov_ota_writer.h"
#include "gw_prov_ota.h"

#include <string.h>

#define KIB(bytes) ((uint32_t)((bytes) / 1024u))
#define VERIFY_YIELD 0x1000u
#define NO_LENGTH 0xFFFFFFFFu

/* The write buffer is the receive buffer: a chunk never exceeds it. */
typedef char gw_ota_writer_head_fits[GW_OTA_WRITER_MAX_HEAD >= GW_OTA_WRITER_MIN_BUFFER ? 1 : -1];

/* ------------------------------------------------------------ helpers */

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int lower(int c)
{
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

static int span_ieq(const char *p, size_t n, const char *s)
{
    size_t i;

    if (strlen(s) != n)
        return 0;
    for (i = 0; i < n; ++i) {
        if (lower((unsigned char)p[i]) != s[i])
            return 0;
    }
    return 1;
}

/* Unsigned decimal without sign; leading zeros allowed; fits in 32 bits. */
static int parse_u32(const char *p, size_t n, uint32_t *value)
{
    uint32_t v = 0;
    size_t i;

    if (n == 0 || n > 10)
        return -1;
    for (i = 0; i < n; ++i) {
        uint32_t d;

        if (p[i] < '0' || p[i] > '9')
            return -1;
        d = (uint32_t)(p[i] - '0');
        if (v > (0xFFFFFFFFu - d) / 10u)
            return -1;
        v = v * 10u + d;
    }
    *value = v;
    return 0;
}

static size_t trim_end(const char *p, size_t n)
{
    while (n && (p[n - 1] == ' ' || p[n - 1] == '\t'))
        --n;
    return n;
}

/* ------------------------------------------------------------ HTTP */

int gw_ota_parse_http_head(const char *buf, size_t len, uint32_t *status,
                           uint32_t *content_length, size_t *head_len)
{
    size_t end = 0, pos, line_end;
    int have_length = 0;

    if (!buf || !status || !content_length || !head_len)
        return GW_OTA_ERR_HTTP;
    /* Find the blank line ("\r\n\r\n" or "\n\n"). */
    for (pos = 0; pos < len; ++pos) {
        if (buf[pos] != '\n')
            continue;
        if (pos + 1 < len && buf[pos + 1] == '\n') {
            end = pos + 2;
            break;
        }
        if (pos + 2 < len && buf[pos + 1] == '\r' && buf[pos + 2] == '\n') {
            end = pos + 3;
            break;
        }
    }
    if (!end)
        return len >= GW_OTA_WRITER_MAX_HEAD ? GW_OTA_ERR_HTTP : 1;
    if (end > GW_OTA_WRITER_MAX_HEAD)
        return GW_OTA_ERR_HTTP;

    /* Status line: "HTTP/1.x NNN reason". */
    line_end = (size_t)((const char *)memchr(buf, '\n', end) - buf);
    if (line_end < 12 || memcmp(buf, "HTTP/1.", 7) != 0 || (buf[7] != '0' && buf[7] != '1') ||
        buf[8] != ' ' || (buf[12] != ' ' && buf[12] != '\r' && buf[12] != '\n'))
        return GW_OTA_ERR_HTTP;
    if (parse_u32(buf + 9, 3, status) != 0)
        return GW_OTA_ERR_HTTP;

    *content_length = NO_LENGTH;
    for (pos = line_end + 1; pos < end;) {
        const char *line = buf + pos, *colon;
        size_t n = (size_t)((const char *)memchr(line, '\n', end - pos) - line), key, value_len;

        pos += n + 1;
        if (n && line[n - 1] == '\r')
            --n;
        if (n == 0)
            break; /* blank line */
        colon = memchr(line, ':', n);
        if (!colon)
            return GW_OTA_ERR_HTTP;
        key = (size_t)(colon - line);
        if (!span_ieq(line, key, "content-length"))
            continue;
        if (have_length)
            return GW_OTA_ERR_HTTP;
        ++colon;
        value_len = n - key - 1;
        while (value_len && (*colon == ' ' || *colon == '\t')) {
            ++colon;
            --value_len;
        }
        value_len = trim_end(colon, value_len);
        if (parse_u32(colon, value_len, content_length) != 0 || *content_length == NO_LENGTH)
            return GW_OTA_ERR_HTTP;
        have_length = 1;
    }
    *head_len = end;
    return GW_OTA_OK;
}

static size_t put_text(char *out, size_t cap, size_t len, const char *s)
{
    size_t n = strlen(s);

    if (len > cap || n > cap - len)
        return cap + 1;
    memcpy(out + len, s, n);
    return len + n;
}

int gw_ota_format_get(char *out, size_t cap, const char *resource, uint32_t host_be,
                      uint16_t port)
{
    struct gw_ota_target target;
    char where[GW_OTA_TARGET_TEXT];
    size_t len = 0, i;

    if (!out || !resource || !resource[0] || port == 0 || !gw_ota_host_ok(host_be))
        return -1;
    for (i = 0; resource[i]; ++i) {
        if (resource[i] <= 0x20 || resource[i] >= 0x7f)
            return -1;
    }
    target.host_be = host_be;
    target.port = port;
    if (gw_ota_format_target(where, sizeof(where), &target) < 0)
        return -1;
    len = put_text(out, cap, len, "GET /");
    len = put_text(out, cap, len, resource);
    len = put_text(out, cap, len, " HTTP/1.0\r\nHost: ");
    len = put_text(out, cap, len, where);
    len = put_text(out, cap, len, "\r\nConnection: close\r\n\r\n");
    if (len >= cap)
        return -1;
    out[len] = '\0';
    return (int)len;
}

/* ------------------------------------------------------------ writer */

struct writer {
    const struct gw_ota_io *io;
    uint32_t running, target, image_len, checksum, content_length;
    uint32_t erased_end; /* exclusive, physical */
    uint32_t pos;        /* image bytes consumed (signature included) */
    uint32_t written;    /* image bytes written to flash */
    uint8_t hdr[GW_OTA_FILE_HEADER_LEN];
    uint8_t first[GW_OTA_FILE_HEADER_LEN]; /* header of the probe connection */
    uint32_t hdr_len;
    uint8_t sign[8];
    uint8_t open;
};

static void report(const struct writer *w, enum gw_ota_stage stage, uint32_t value)
{
    if (w->io->report)
        w->io->report(w->io->ctx, stage, value);
}

static void close_stream(struct writer *w)
{
    if (w->open && w->io->close)
        w->io->close(w->io->ctx);
    w->open = 0;
}

static int fail(struct writer *w, enum gw_ota_stage stage, int code)
{
    close_stream(w);
    report(w, stage, (uint32_t)-code);
    return code;
}

/* 1 if [addr, addr + len) lies inside the target's image extent. */
static int inside_target(const struct writer *w, uint32_t addr, uint32_t len)
{
    return addr >= w->target && len <= w->image_len && addr - w->target <= w->image_len - len;
}

static int crosses(uint32_t before, uint32_t after)
{
    return before == 0 || before / GW_OTA_WRITER_PROGRESS_STEP != after / GW_OTA_WRITER_PROGRESS_STEP;
}

/* Erases the whole image extent, in order, each sector once. */
static int erase_all(struct writer *w)
{
    uint32_t end = w->target + w->image_len;

    while (w->erased_end < end) {
        uint32_t sector = w->erased_end, done = sector + GW_OTA_SECTOR - w->target;

        if (!inside_target(w, sector, GW_OTA_SECTOR))
            return GW_OTA_ERR_GUARD;
        if (crosses(sector - w->target, done) || done == w->image_len)
            report(w, GW_OTA_STAGE_ERASE, KIB(done));
        if (w->io->erase(w->io->ctx, sector) != 0)
            return GW_OTA_ERR_ERASE;
        w->erased_end = sector + GW_OTA_SECTOR;
        if (w->io->yield)
            w->io->yield(w->io->ctx);
    }
    return GW_OTA_OK;
}

static int write_image(struct writer *w, const uint8_t *data, uint32_t len)
{
    uint32_t addr = w->target + w->pos;

    /* Only into the already erased extent, never the signature bytes. */
    if (!inside_target(w, addr, len) || w->pos < 8u || addr + len > w->erased_end)
        return GW_OTA_ERR_GUARD;
    if (crosses(w->written, w->written + len) || w->pos + len == w->image_len)
        report(w, GW_OTA_STAGE_WRITE, KIB(w->pos + len));
    if (w->io->write(w->io->ctx, addr, data, len) != 0)
        return GW_OTA_ERR_WRITE;
    w->written += len;
    return GW_OTA_OK;
}

/* Header and target checks of the probe; nothing is erased before both pass. */
static int accept_header(struct writer *w)
{
    int r = gw_ota_check_file_header(w->hdr, sizeof(w->hdr));

    if (r != GW_OTA_OK)
        return r;
    w->checksum = le32(w->hdr + 16);
    w->image_len = le32(w->hdr + 20);
    if (w->running == GW_OTA_SLOT_A)
        w->target = GW_OTA_SLOT_B;
    else if (w->running == GW_OTA_SLOT_B)
        w->target = GW_OTA_SLOT_A;
    else
        return GW_OTA_ERR_SLOT;
    r = gw_ota_check_extent(1u, w->target, w->running, w->image_len);
    if (r != GW_OTA_OK)
        return r;
    w->erased_end = w->target;
    return GW_OTA_OK;
}

/* Opens a connection and reads the HTTP head and the 32-byte file header
 * into w->hdr. Body bytes received after the header are left in
 * buf[*rest, *rest + *rest_len). stage: the stage reported for a refused
 * head (REJECTED before the erase, FAILED after it). */
static int open_header(struct writer *w, uint8_t *buf, enum gw_ota_stage stage,
                       uint32_t *rest, uint32_t *rest_len)
{
    uint32_t status = 0, len = 0, take;
    size_t head_len = 0;
    int r = 1;

    if (w->io->connect(w->io->ctx) != 0)
        return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_CONNECT);
    w->open = 1;
    /* Response head (bounded). */
    while (r == 1) {
        int n;

        if (len >= GW_OTA_WRITER_MAX_HEAD)
            return fail(w, stage, GW_OTA_ERR_HTTP);
        n = w->io->recv(w->io->ctx, buf + len, GW_OTA_WRITER_MAX_HEAD - len);
        if (n < 0)
            return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_RECV);
        if (n == 0)
            return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_TRUNCATED);
        if ((uint32_t)n > GW_OTA_WRITER_MAX_HEAD - len)
            return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_RECV);
        len += (uint32_t)n;
        r = gw_ota_parse_http_head((const char *)buf, len, &status, &w->content_length,
                                   &head_len);
    }
    if (r != GW_OTA_OK || status != 200u)
        return fail(w, stage, GW_OTA_ERR_HTTP);
    /* File header: what followed the head, then more if needed. */
    w->hdr_len = 0;
    *rest = (uint32_t)head_len;
    *rest_len = len - (uint32_t)head_len;
    for (;;) {
        int n;

        take = GW_OTA_FILE_HEADER_LEN - w->hdr_len;
        take = take < *rest_len ? take : *rest_len;
        memcpy(w->hdr + w->hdr_len, buf + *rest, take);
        w->hdr_len += take;
        *rest += take;
        *rest_len -= take;
        if (w->hdr_len == GW_OTA_FILE_HEADER_LEN)
            return GW_OTA_OK;
        n = w->io->recv(w->io->ctx, buf, GW_OTA_WRITER_MAX_HEAD);
        if (n < 0)
            return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_RECV);
        if (n == 0)
            return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_TRUNCATED);
        if ((uint32_t)n > GW_OTA_WRITER_MAX_HEAD)
            return fail(w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_RECV);
        *rest = 0;
        *rest_len = (uint32_t)n;
    }
}

/* Content-Length, when present, must cover exactly the file header + image. */
static int length_ok(const struct writer *w)
{
    return w->content_length == NO_LENGTH ||
           w->content_length == GW_OTA_FILE_HEADER_LEN + le32(w->hdr + 20);
}

/* Consumes image bytes. Returns 1 when the image is complete (later bytes
 * are ignored), 0 when more are needed, or an error (stage reported). */
static int feed(struct writer *w, const uint8_t *data, uint32_t len)
{
    while (len) {
        uint32_t take;
        int r;

        if (w->pos < 8u) {
            take = 8u - w->pos < len ? 8u - w->pos : len;
            memcpy(w->sign + w->pos, data, take);
        } else {
            take = w->image_len - w->pos < len ? w->image_len - w->pos : len;
            if ((r = write_image(w, data, take)) != GW_OTA_OK)
                return fail(w, GW_OTA_STAGE_FAILED, r);
        }
        w->pos += take;
        data += take;
        len -= take;
        if (w->pos == w->image_len)
            return 1;
    }
    return 0;
}

/* SDK verify_ota_checksum(): byte sum of image bytes 8.. read back from the
 * flash plus the eight signature bytes. */
static int verify_checksum(struct writer *w, uint8_t *buf, uint32_t cap)
{
    uint32_t sum = 0, offset, since_yield = 0, i;

    for (i = 0; i < 8u; ++i)
        sum += w->sign[i];
    for (offset = 8u; offset < w->image_len;) {
        uint32_t n = w->image_len - offset < cap ? w->image_len - offset : cap;

        if (w->io->read(w->io->ctx, w->target + offset, buf, n) != 0)
            return GW_OTA_ERR_READ;
        for (i = 0; i < n; ++i)
            sum += buf[i];
        offset += n;
        since_yield += n;
        if (since_yield >= VERIFY_YIELD && w->io->yield) {
            w->io->yield(w->io->ctx);
            since_yield = 0;
        }
    }
    return sum == w->checksum ? GW_OTA_OK : GW_OTA_ERR_CHECKSUM;
}

static int read_target(void *ctx, uint32_t offset, uint8_t *out, uint32_t len)
{
    const struct writer *w = ctx;

    if (offset > w->image_len || len > w->image_len - offset)
        return -1;
    return w->io->read(w->io->ctx, w->target + offset, out, len) == 0 ? 0 : -1;
}

/* New signature first; the running slot's word 0 is cleared only when the
 * new image is OTA1 (the loader prefers a valid OTA2). */
static int switch_slot(struct writer *w)
{
    static const uint8_t zero[4] = { 0, 0, 0, 0 };
    uint8_t back[8];

    report(w, GW_OTA_STAGE_SWITCH, 0);
    if (w->io->write(w->io->ctx, w->target, w->sign, sizeof(w->sign)) != 0 ||
        w->io->read(w->io->ctx, w->target, back, sizeof(back)) != 0 ||
        memcmp(back, w->sign, sizeof(back)) != 0)
        return GW_OTA_ERR_SWITCH;
    if (w->target == GW_OTA_SLOT_B)
        return GW_OTA_OK;
    /* The only write ever made to the running image: 4 bytes at its start. */
    if (w->io->write(w->io->ctx, w->running, zero, sizeof(zero)) != 0 ||
        w->io->read(w->io->ctx, w->running, back, sizeof(zero)) != 0 ||
        memcmp(back, zero, sizeof(zero)) != 0)
        return GW_OTA_ERR_SWITCH;
    return GW_OTA_OK;
}

int gw_ota_install(const struct gw_ota_io *io, uint32_t running, uint8_t *buf, uint32_t cap)
{
    struct gw_ota_image_info info;
    struct writer w;
    uint32_t rest = 0, rest_len = 0;
    int r;

    memset(&w, 0, sizeof(w));
    w.io = io;
    w.running = running;
    if (!io || !io->connect || !io->recv || !io->erase || !io->write || !io->read || !buf ||
        cap < GW_OTA_WRITER_MAX_HEAD || (running != GW_OTA_SLOT_A && running != GW_OTA_SLOT_B)) {
        if (io)
            fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_ARGS);
        return GW_OTA_ERR_ARGS;
    }

    /* 1. Probe: head, file header, target; then close. */
    if ((r = open_header(&w, buf, GW_OTA_STAGE_REJECTED, &rest, &rest_len)) != GW_OTA_OK)
        return r;
    if ((r = accept_header(&w)) != GW_OTA_OK)
        return fail(&w, GW_OTA_STAGE_REJECTED, r);
    if (!length_ok(&w))
        return fail(&w, GW_OTA_STAGE_REJECTED, GW_OTA_ERR_LENGTH);
    memcpy(w.first, w.hdr, sizeof(w.first));
    close_stream(&w);
    report(&w, GW_OTA_STAGE_HEADER_OK, KIB(w.image_len));

    /* 2. Erase the whole extent while no data is in flight. */
    if ((r = erase_all(&w)) != GW_OTA_OK)
        return fail(&w, GW_OTA_STAGE_FAILED, r);

    /* 3. Download again: the same file, written into the erased extent. */
    if ((r = open_header(&w, buf, GW_OTA_STAGE_FAILED, &rest, &rest_len)) != GW_OTA_OK)
        return r;
    if (memcmp(w.hdr, w.first, sizeof(w.first)) != 0)
        return fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_CHANGED);
    if (!length_ok(&w))
        return fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_LENGTH);
    r = feed(&w, buf + rest, rest_len);
    while (r == 0) {
        int n = io->recv(io->ctx, buf, cap);

        if (n < 0)
            return fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_RECV);
        if (n == 0)
            return fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_TRUNCATED);
        if ((uint32_t)n > cap)
            return fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_RECV);
        r = feed(&w, buf, (uint32_t)n);
    }
    if (r < 0)
        return r;
    close_stream(&w);

    /* 4. Read-back verification. */
    if ((r = verify_checksum(&w, buf, cap)) != GW_OTA_OK)
        return fail(&w, GW_OTA_STAGE_VERIFY_FAILED, r);
    /* Signature "81958711", five segment headers, padding end, board id. */
    if ((r = gw_ota_check_image(read_target, &w, w.image_len, w.sign)) != GW_OTA_OK)
        return fail(&w, GW_OTA_STAGE_VERIFY_FAILED, r);
    report(&w, GW_OTA_STAGE_VERIFY_OK, KIB(w.image_len));

    /* 5. Boot record of the new image and backup of the running one. */
    info.target = w.target;
    info.running = w.running;
    info.image_len = w.image_len;
    info.checksum = w.checksum;
    if (io->prepare && io->prepare(io->ctx, &info) != 0)
        return fail(&w, GW_OTA_STAGE_FAILED, GW_OTA_ERR_PREPARE);

    /* 6. Switch. */
    if ((r = switch_slot(&w)) != GW_OTA_OK)
        return fail(&w, GW_OTA_STAGE_FAILED, r);
    return GW_OTA_OK;
}

/* ------------------------------------------------------------ status */

static const char *const k_stage_names[GW_OTA_STAGE_COUNT] = {
    "idle", "start", "header_ok", "erase", "write", "verify_ok", "switch", "reboot",
    "rejected", "verify_failed", "failed"
};

const char *gw_ota_stage_name(enum gw_ota_stage stage)
{
    return (unsigned)stage < GW_OTA_STAGE_COUNT ? k_stage_names[stage] : "unknown";
}

const char *gw_ota_error_name(int32_t code)
{
    switch (code) {
    case GW_OTA_OK: return "none";
    case GW_OTA_ERR_SHORT: return "short";
    case GW_OTA_ERR_COUNT: return "image_count";
    case GW_OTA_ERR_ID: return "image_id";
    case GW_OTA_ERR_HDRLEN: return "header_length";
    case GW_OTA_ERR_SIZE: return "size";
    case GW_OTA_ERR_OFFSET: return "offset";
    case GW_OTA_ERR_SLOT: return "slot";
    case GW_OTA_ERR_EXTENT: return "extent";
    case GW_OTA_ERR_SIGNATURE: return "signature";
    case GW_OTA_ERR_LAYOUT: return "layout";
    case GW_OTA_ERR_BOARD: return "wrong_board";
    case GW_OTA_ERR_READ: return "flash_read";
    case GW_OTA_ERR_HTTP: return "http";
    case GW_OTA_ERR_LENGTH: return "content_length";
    case GW_OTA_ERR_RECV: return "receive";
    case GW_OTA_ERR_TRUNCATED: return "truncated";
    case GW_OTA_ERR_ERASE: return "flash_erase";
    case GW_OTA_ERR_WRITE: return "flash_write";
    case GW_OTA_ERR_CHECKSUM: return "checksum";
    case GW_OTA_ERR_SWITCH: return "switch";
    case GW_OTA_ERR_GUARD: return "guard";
    case GW_OTA_ERR_CONNECT: return "connect";
    case GW_OTA_ERR_ARGS: return "args";
    case GW_OTA_ERR_CHANGED: return "file_changed";
    case GW_OTA_ERR_PREPARE: return "boot_record";
    default: return "unknown";
    }
}

void gw_ota_status_update(struct gw_ota_status *s, enum gw_ota_stage stage, uint32_t value)
{
    if (!s || (unsigned)stage >= GW_OTA_STAGE_COUNT)
        return;
    switch (stage) {
    case GW_OTA_STAGE_START:
        s->error = 0;
        s->image_kib = s->erased_kib = s->written_kib = 0;
        s->erase_ms = s->write_ms = s->read_ms = s->recv_ms = s->total_ms = 0;
        s->pool_min = s->pool_size = 0;
        s->rx_nopbuf = 0;
        ++s->attempts;
        break;
    case GW_OTA_STAGE_HEADER_OK:
        s->image_kib = value;
        break;
    case GW_OTA_STAGE_ERASE:
        s->erased_kib = value;
        break;
    case GW_OTA_STAGE_WRITE:
        s->written_kib = value;
        break;
    case GW_OTA_STAGE_REJECTED:
    case GW_OTA_STAGE_VERIFY_FAILED:
    case GW_OTA_STAGE_FAILED:
        s->error = -(int32_t)(value & 0x7FFFFFFFu);
        break;
    default:
        break;
    }
    s->stage = (uint8_t)stage;
}

static size_t put_number(char *out, size_t cap, size_t len, uint32_t v)
{
    char digits[10];
    size_t n = 0;

    do {
        digits[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n && len < cap)
        out[len++] = digits[--n];
    return n ? cap + 1 : len;
}

static size_t put_field(char *out, size_t cap, size_t len, const char *name, uint32_t v)
{
    len = put_text(out, cap, len, name);
    return len > cap ? len : put_number(out, cap, len, v);
}

int gw_ota_format_status(char *out, size_t cap, const struct gw_ota_status *s)
{
    size_t len = 0;

    if (!out || !s || cap == 0)
        return -1;
    len = put_text(out, cap, len, "state=");
    len = put_text(out, cap, len, gw_ota_stage_name((enum gw_ota_stage)s->stage));
    len = put_text(out, cap, len, " error=");
    if (s->error < 0)
        len = put_text(out, cap, len, "-");
    len = put_number(out, cap, len, s->error < 0 ? (uint32_t)-(s->error) : (uint32_t)s->error);
    len = put_text(out, cap, len, " reason=");
    len = put_text(out, cap, len, gw_ota_error_name(s->error));
    len = put_field(out, cap, len, " image_kib=", s->image_kib);
    len = put_field(out, cap, len, " erased_kib=", s->erased_kib);
    len = put_field(out, cap, len, " written_kib=", s->written_kib);
    len = put_field(out, cap, len, " attempts=", s->attempts);
    len = put_field(out, cap, len, " erase_ms=", s->erase_ms);
    len = put_field(out, cap, len, " write_ms=", s->write_ms);
    len = put_field(out, cap, len, " read_ms=", s->read_ms);
    len = put_field(out, cap, len, " recv_ms=", s->recv_ms);
    len = put_field(out, cap, len, " total_ms=", s->total_ms);
    if (s->pool_size) {
        len = put_field(out, cap, len, " pool_min=", s->pool_min);
        len = put_field(out, cap, len, "/", s->pool_size);
    } else {
        len = put_text(out, cap, len, " pool_min=none");
    }
    len = put_field(out, cap, len, " rx_nopbuf=", s->rx_nopbuf);
    len = put_text(out, cap, len, "\n");
    if (len >= cap)
        return -1;
    out[len] = '\0';
    return (int)len;
}
