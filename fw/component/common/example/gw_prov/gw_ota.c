/*
 * TYZB1 LAN OTA glue (see gw_ota.h). Tasks: "gw_ota_srv" (listener on
 * <STA IP>:GW_OTA_LISTEN_PORT, follows the STA address) and "gw_ota" (one
 * update at a time, alive only while it runs). The request parser, the gate
 * and the image checks are the pure gw_prov_ota.c; the download, flash
 * sequencing, read-back verification and slot switch are the pure
 * gw_prov_ota_writer.c. This file only binds them to lwIP sockets and to the
 * flash_api calls that the credential store already uses on this board.
 * Nothing here logs credentials.
 */
#include "gw_zigbee.h"
#include "gw_ota.h"
#include "gw_boot.h"

#include <FreeRTOS.h>
#include <task.h>
#include <platform/platform_stdlib.h>

#include <lwip/sockets.h>
#include <lwip/memp.h>
#include <lwip/priv/memp_priv.h>
#include <lwip/sys.h>
#include <lwip/tcp.h>
#include <lwip/priv/tcp_priv.h>
#include <lwip/priv/tcpip_priv.h>

#include <device_lock.h>
#include "flash_api.h"
#include "rtl8721d_ota.h"
#include "socket_tcp_trx/gateway_diag.h"

#include "gw_led.h"
#include "gw_prov.h"
#include "gw_prov_config.h"
#include "gw_prov_ota.h"
#include "gw_prov_ota_writer.h"
#include "gw_prov_sdk.h"

#define SERVER_STACK_WORDS 768
#define OTA_STACK_WORDS 1536
#define SERVER_PRIORITY (tskIDLE_PRIORITY + 1)
#define OTA_PRIORITY (tskIDLE_PRIORITY + 1)
#define SERVER_RECV_MS 3000u
#define SERVER_DEADLINE_MS 5000u
#define SERVER_IDLE_MS 500u
#define SERVER_REBIND_MS 1000u
/* A failing rebind is logged on the first try and then every this many. */
#define SERVER_REBIND_LOG_EVERY 10u
/* Lets the HTTP reply leave before the download starts. */
#define OTA_START_DELAY_MS 500u
/* Connect, send and receive timeout towards the image server. */
#define OTA_NET_TIMEOUT_S 15
/* Gives the :81 diag task (one line per 100 ms) time to ship an event
 * before the first erase, the first write and the switch. */
#define OTA_EVENT_FLUSH_MS 300u
#define REBOOT_DELAY_MS 500u
/* tyzb1-v1.0: receive window of the download connection (see
 * window_adjust() and fw/README.md section 5). */
#define OTA_RCV_WND ((uint32_t)GW_OTA_RCV_WND_SEGS * TCP_MSS)

typedef char gw_ota_window_below_tcp_wnd[OTA_RCV_WND < TCP_WND ? 1 : -1];

/* Wi-Fi RX frames dropped for lack of a PBUF_POOL buffer since boot
 * (fw/patches/0015, ethernetif_recv()). */
extern volatile uint32_t gw_eth_rx_nopbuf;

static struct gw_ota_gate s_gate;
static struct gw_ota_target s_target;
static char s_host[16];
static char s_request[GW_OTA_MAX_REQUEST];
static struct gw_ota_status s_status;
static uint8_t s_buf[GW_OTA_WRITER_MAX_HEAD];
static flash_t s_flash;
static int s_fd = -1;
static uint32_t s_running;
static uint8_t s_flushed_erase, s_flushed_write;
static volatile uint8_t s_reboot_requested;
static volatile uint32_t s_bound_ip;
static uint32_t s_nopbuf_start, s_started_ms;
static uint16_t s_local_port;   /* of the open download connection */

static uint32_t running_slot(void)
{
    return ota_get_cur_index() == OTA_INDEX_1 ? GW_OTA_SLOT_A : GW_OTA_SLOT_B;
}

/* ------------------------------------------------------------ progress */

static const enum gateway_diag_event k_diag[GW_OTA_STAGE_COUNT] = {
    GW_DIAG_EVENT_COUNT,       /* idle: no event */
    GW_DIAG_OTA_START,
    GW_DIAG_OTA_HEADER_OK,
    GW_DIAG_OTA_ERASE,
    GW_DIAG_OTA_WRITE,
    GW_DIAG_OTA_VERIFY_OK,
    GW_DIAG_OTA_SWITCH,
    GW_DIAG_OTA_REBOOT,
    GW_DIAG_OTA_REJECTED,
    GW_DIAG_OTA_VERIFY_FAILED,
    GW_DIAG_OTA_FAILED,
};

static void ota_report(void *ctx, enum gw_ota_stage stage, uint32_t value)
{
    int flush = 0;

    (void)ctx;
    if ((unsigned)stage >= GW_OTA_STAGE_COUNT)
        return;
    taskENTER_CRITICAL();
    gw_ota_status_update(&s_status, stage, value);
    taskEXIT_CRITICAL();
    if (k_diag[stage] != GW_DIAG_EVENT_COUNT)
        gateway_diag_event(k_diag[stage], (unsigned long)value);
    printf("gw_ota: %s %d\n", gw_ota_stage_name(stage), (int)value);
    switch (stage) {
    case GW_OTA_STAGE_HEADER_OK:
    case GW_OTA_STAGE_SWITCH:
    case GW_OTA_STAGE_REBOOT:
        flush = 1;
        break;
    case GW_OTA_STAGE_ERASE:
        flush = !s_flushed_erase;
        s_flushed_erase = 1;
        break;
    case GW_OTA_STAGE_WRITE:
        flush = !s_flushed_write;
        s_flushed_write = 1;
        break;
    default:
        break;
    }
    if (flush)
        vTaskDelay(pdMS_TO_TICKS(OTA_EVENT_FLUSH_MS));
}

/* ------------------------------------------------------------ metrics */

/* Adds the time since t0 to one of the s_status counters. */
static void add_ms(uint32_t *counter, uint32_t t0)
{
    uint32_t d = gw_now_ms() - t0;

    taskENTER_CRITICAL();
    *counter += d;
    taskEXIT_CRITICAL();
}

/* Free buffers in lwIP's PBUF_POOL (the Wi-Fi RX path allocates from it). */
static uint16_t pool_free(void)
{
    const struct memp_desc *desc = memp_pools[MEMP_PBUF_POOL];
    const struct memp *m;
    uint16_t n = 0;
    SYS_ARCH_DECL_PROTECT(level);

    SYS_ARCH_PROTECT(level);
    for (m = *desc->tab; m && n < desc->num; m = m->next)
        ++n;
    SYS_ARCH_UNPROTECT(level);
    return n;
}

static void sample_pool(void)
{
    uint16_t n = pool_free();

    taskENTER_CRITICAL();
    if (!s_status.pool_size || n < s_status.pool_min)
        s_status.pool_min = n;
    s_status.pool_size = (uint16_t)PBUF_POOL_SIZE;
    taskEXIT_CRITICAL();
}

/* ------------------------------------------------------------ flash */

/* Independent of the writer's own guard: the inactive slot's image window
 * only (its reserved backup/state sectors belong to gw_boot.c), plus the one
 * 4-byte zero write at the running slot's start (switch into OTA1). */
static int flash_span_ok(uint32_t addr, uint32_t len, int erase, const uint8_t *data)
{
    uint32_t start, end, target = s_running == GW_OTA_SLOT_A ? GW_OTA_SLOT_B : GW_OTA_SLOT_A;

    if (!erase && addr == s_running && len == 4u && data &&
        (data[0] | data[1] | data[2] | data[3]) == 0)
        return 1;
    start = target;
    end = target + GW_OTA_MAX_IMAGE_LEN;
    if (erase && (addr % GW_OTA_SECTOR || len != GW_OTA_SECTOR))
        return 0;
    return len && addr >= start && addr < end && len <= end - addr;
}

static int ota_erase(void *ctx, uint32_t sector)
{
    uint32_t t0 = gw_now_ms();

    (void)ctx;
    if (!flash_span_ok(sector, GW_OTA_SECTOR, 1, NULL))
        return -1;
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    flash_erase_sector(&s_flash, sector);
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    add_ms(&s_status.erase_ms, t0);
    return 0;
}

/* flash_stream_write() keeps interrupts off (FLASH_Write_Lock: cpsid i,
 * SysTick stopped, KM0 parked) for its whole length, about 86 twelve-byte
 * programs per KiB. The pieces end at GW_OTA_WRITE_PIECE (page) boundaries,
 * so the Wi-Fi RX interrupt waits at most one page program series. */
static int ota_write(void *ctx, uint32_t addr, const uint8_t *data, uint32_t len)
{
    uint32_t t0 = gw_now_ms(), done = 0;
    int ok = 1;

    (void)ctx;
    if (!data || !flash_span_ok(addr, len, 0, data))
        return -1;
    while (ok && done < len) {
        uint32_t at = addr + done, n = GW_OTA_WRITE_PIECE - at % GW_OTA_WRITE_PIECE;

        if (n > len - done)
            n = len - done;
        device_mutex_lock(RT_DEV_LOCK_FLASH);
        ok = flash_stream_write(&s_flash, at, n, (uint8_t *)data + done) == 1;
        device_mutex_unlock(RT_DEV_LOCK_FLASH);
        done += n;
    }
    add_ms(&s_status.write_ms, t0);
    return ok ? 0 : -1;
}

static int ota_read(void *ctx, uint32_t addr, uint8_t *out, uint32_t len)
{
    uint32_t t0 = gw_now_ms();
    int ok;

    (void)ctx;
    if (!out || !len || addr >= 0x200000u || len > 0x200000u - addr)
        return -1;
    device_mutex_lock(RT_DEV_LOCK_FLASH);
    ok = flash_stream_read(&s_flash, addr, len, out) == 1;
    device_mutex_unlock(RT_DEV_LOCK_FLASH);
    add_ms(&s_status.read_ms, t0);
    return ok ? 0 : -1;
}

static void ota_yield(void *ctx)
{
    (void)ctx;
    vTaskDelay(1);
}

static int ota_recv(void *ctx, uint8_t *buf, uint32_t cap)
{
    uint32_t t0 = gw_now_ms();
    int n;

    (void)ctx;
    if (s_fd < 0)
        return -1;
    n = recv(s_fd, buf, cap, 0);
    add_ms(&s_status.recv_ms, t0);
    /* Just after data arrived the download's share of the pool is largest. */
    sample_pool();
    return n;
}

/* ------------------------------------------------------------ receive window */

/*
 * Why (fw/README.md section 5): during the write phase of tyzb1-v1.0 the
 * Wi-Fi driver logged "Cannot allocate pbuf to receive packet" about 40
 * times per install. The writer drains the socket only as fast as it can
 * program flash, so the server keeps the whole receive window in flight:
 * TCP_WND = 5 x 1460 B = 5 full frames, each a chain of three 508-byte
 * PBUF_POOL buffers (ethernetif_recv(): pbuf_alloc(PBUF_RAW, 1514,
 * PBUF_POOL)), plus the partly read segment the socket keeps (lastdata):
 * up to 18 of the 20 buffers. Any other frame (ARP, mDNS, the bridge, the
 * :81 ACKs) then finds no buffer. The erase phase holds no connection and
 * logged none, although each sector erase keeps interrupts off far longer
 * than a page program: the occupancy, not the interrupt latency, is the
 * cause. lwIP 2.0.3 has no per-socket window option (SO_RCVBUF is UDP/RAW
 * only, LWIP_SO_RCVBUF 0), so the download connection's window is lowered
 * to OTA_RCV_WND in the tcpip thread right after the handshake, before the
 * GET (the segment that carries it is the first the server reads; it has
 * sent nothing yet). From then on rcv_wnd + unread bytes = OTA_RCV_WND
 * (tcp_receive subtracts, tcp_recved adds), so the connection holds at most
 * 3 frames (9 buffers) plus the lastdata chain (3). Before the close the
 * difference is given back, so a fully read connection still ends with FIN
 * (tcp_close_shutdown() sends RST when rcv_wnd != TCP_WND).
 */
struct window_call {
    struct tcpip_api_call_data call; /* first member: cast from the callback */
    uint32_t remote_ip;              /* network order */
    uint16_t local_port, remote_port;
    int32_t delta;                   /* > 0 clamp by, < 0 give back */
};

/* tcpip thread. */
static err_t window_adjust(struct tcpip_api_call_data *call)
{
    struct window_call *w = (struct window_call *)call;
    struct tcp_pcb *pcb;

    for (pcb = tcp_active_pcbs; pcb; pcb = pcb->next) {
        if (pcb->local_port != w->local_port || pcb->remote_port != w->remote_port ||
            ip_addr_get_ip4_u32(&pcb->remote_ip) != w->remote_ip)
            continue;
        if (w->delta > 0) {
            /* Only a fresh connection: nothing received, window whole. */
            if (pcb->state != ESTABLISHED || pcb->rcv_wnd != TCP_WND_MAX(pcb) ||
                (uint32_t)w->delta >= pcb->rcv_wnd)
                return ERR_VAL;
            pcb->rcv_wnd -= (tcpwnd_size_t)w->delta;
            pcb->rcv_ann_wnd = pcb->rcv_wnd;
            pcb->rcv_ann_right_edge = pcb->rcv_nxt + pcb->rcv_wnd;
        } else {
            uint32_t wnd = (uint32_t)pcb->rcv_wnd + (uint32_t)-w->delta;

            pcb->rcv_wnd = (tcpwnd_size_t)(wnd > TCP_WND_MAX(pcb) ? TCP_WND_MAX(pcb) : wnd);
        }
        return ERR_OK;
    }
    return ERR_VAL;
}

static int window_call(int fd, int32_t delta, uint16_t *local_port)
{
    struct window_call w;
    struct sockaddr_in local;
    socklen_t size = sizeof(local);

    memset(&w, 0, sizeof(w));
    if (local_port && *local_port) {
        w.local_port = *local_port;
    } else {
        if (getsockname(fd, (struct sockaddr *)&local, &size) != 0)
            return -1;
        w.local_port = ntohs(local.sin_port);
    }
    w.remote_ip = s_target.host_be;
    w.remote_port = s_target.port;
    w.delta = delta;
    if (tcpip_api_call(window_adjust, &w.call) != ERR_OK)
        return -1;
    if (local_port)
        *local_port = w.local_port;
    return 0;
}

static int open_server(void);

static int ota_connect(void *ctx)
{
    (void)ctx;
    s_fd = open_server();
    return s_fd < 0 ? -1 : 0;
}

static void ota_close(void *ctx)
{
    (void)ctx;
    if (s_fd >= 0) {
        if (s_local_port)
            (void)window_call(s_fd, -(int32_t)(TCP_WND - OTA_RCV_WND), &s_local_port);
        close(s_fd);
    }
    s_fd = -1;
    s_local_port = 0;
}

static int ota_prepare(void *ctx, const struct gw_ota_image_info *info)
{
    (void)ctx;
    return gw_boot_prepare(info->running, info->target, info->image_len,
                           s_target.rollback_test, s_target.cut);
}

/* ------------------------------------------------------------ network */

static int send_all(int fd, const char *data, size_t len)
{
    while (len) {
        int n = send(fd, data, len, 0);

        if (n <= 0)
            return -1;
        data += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Connects with a OTA_NET_TIMEOUT_S bound and sends the GET; returns the
 * socket or -1. */
static int open_server(void)
{
    struct timeval timeout = { OTA_NET_TIMEOUT_S, 0 };
    struct sockaddr_in address;
    char request[96];
    fd_set writable;
    socklen_t size = sizeof(int);
    int fd, error = 0, mode = 1, len;

    len = gw_ota_format_get(request, sizeof(request), GW_OTA_RESOURCE, s_target.host_be,
                            s_target.port);
    if (len < 0)
        return -1;
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(s_target.port);
    address.sin_addr.s_addr = s_target.host_be;
    /* Non-blocking connect bounded by select(); errno is not task-safe in
     * this SDK, so the result is taken from SO_ERROR. */
    if (ioctl(fd, FIONBIO, &mode) != 0)
        goto fail;
    (void)connect(fd, (struct sockaddr *)&address, sizeof(address));
    FD_ZERO(&writable);
    FD_SET(fd, &writable);
    if (select(fd + 1, NULL, &writable, NULL, &timeout) != 1 ||
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0)
        goto fail;
    mode = 0;
    if (ioctl(fd, FIONBIO, &mode) != 0)
        goto fail;
    /* Before the GET: the server sends nothing until it has read it. */
    s_local_port = 0;
    if (window_call(fd, (int32_t)(TCP_WND - OTA_RCV_WND), &s_local_port) == 0)
        printf("gw_ota: receive window %d B (TCP_WND %d B)\n", (int)OTA_RCV_WND, (int)TCP_WND);
    else
        printf("gw_ota: receive window not reduced, TCP_WND %d B\n", (int)TCP_WND);
    if (send_all(fd, request, (size_t)len) != 0)
        goto fail;
    return fd;
fail:
    if (s_local_port)
        (void)window_call(fd, -(int32_t)(TCP_WND - OTA_RCV_WND), &s_local_port);
    s_local_port = 0;
    close(fd);
    return -1;
}

/* ------------------------------------------------------------ update task */

/* One LOG line and two :81 events with the evidence for the write phase. */
static void report_metrics(void)
{
    struct gw_ota_status m;

    taskENTER_CRITICAL();
    s_status.total_ms = gw_now_ms() - s_started_ms;
    s_status.rx_nopbuf = gw_eth_rx_nopbuf - s_nopbuf_start;
    m = s_status;
    taskEXIT_CRITICAL();
    gateway_diag_event(GW_DIAG_OTA_POOL_MIN, m.pool_size ? m.pool_min : 0xFFFFu);
    gateway_diag_event(GW_DIAG_OTA_RX_NOPBUF, m.rx_nopbuf);
    printf("gw_ota: total %d ms: erase %d, write %d, read %d, receive wait %d ms; "
           "pbuf pool min free %d of %d, rx frames without pbuf %d\n",
           (int)m.total_ms, (int)m.erase_ms, (int)m.write_ms, (int)m.read_ms, (int)m.recv_ms,
           (int)m.pool_min, (int)m.pool_size, (int)m.rx_nopbuf);
}

static void ota_task(void *arg)
{
    static const struct gw_ota_io io = {
        NULL, ota_connect, ota_close, ota_recv, ota_erase, ota_write, ota_read, ota_yield,
        ota_report, ota_prepare
    };
    int ret;

    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(OTA_START_DELAY_MS));
    gw_led_ota_active(1);
    s_flushed_erase = s_flushed_write = 0;
    s_running = running_slot();
    ota_report(NULL, GW_OTA_STAGE_START, s_target.port);
    s_started_ms = gw_now_ms();
    s_nopbuf_start = gw_eth_rx_nopbuf;
    printf("gw_ota: " GW_BOARD_ID " " GW_PROV_FW_VERSION " pulling http://%s:%d/" GW_OTA_RESOURCE
           "%s, cut after rollback step %d\n", s_host, (int)s_target.port,
           s_target.rollback_test ? " (rollback test)" : "", (int)s_target.cut);
    ret = gw_ota_install(&io, s_running, s_buf, sizeof(s_buf));
    ota_close(NULL);
    report_metrics();
    if (ret == GW_OTA_OK) {
        ota_report(NULL, GW_OTA_STAGE_REBOOT, 0);
        ota_platform_reset();
        for (;;)
            vTaskDelay(pdMS_TO_TICKS(1000));
    }
    printf("gw_ota: update failed (%d %s), running image unchanged\n", ret, gw_ota_error_name(ret));
    gw_led_ota_active(0);
    taskENTER_CRITICAL();
    gw_ota_gate_done(&s_gate);
    taskEXIT_CRITICAL();
    vTaskDelete(NULL);
}

/* Claims the gate and starts the update task. */
static enum gw_ota_decision request(const struct gw_ota_target *target, const char *source,
                                    int *started)
{
    enum gw_ota_decision d;

    *started = 0;
    taskENTER_CRITICAL();
    d = gw_ota_gate_try(&s_gate, gw_prov_sta_ip() != 0, gw_boot_ota_allowed());
    taskEXIT_CRITICAL();
    if (d != GW_OTA_START) {
        printf("gw_ota: %s request refused: %s\n", source,
               d == GW_OTA_BUSY ? "busy" :
               d == GW_OTA_UNCONFIRMED ? "running image not confirmed yet" : "STA not connected");
        return d;
    }
    /* The gate is ours: the target buffers are not shared until it is released. */
    s_target = *target;
    (void)gw_ota_format_ip(s_host, sizeof(s_host), s_target.host_be);
    if (xTaskCreate(ota_task, "gw_ota", OTA_STACK_WORDS, NULL, OTA_PRIORITY, NULL) != pdPASS) {
        printf("gw_ota: task create failed\n");
        taskENTER_CRITICAL();
        gw_ota_gate_done(&s_gate);
        taskEXIT_CRITICAL();
        return d;
    }
    *started = 1;
    printf("gw_ota: %s request accepted\n", source);
    return d;
}

void gw_ota_button(void)
{
    struct gw_ota_target target;
    int started;

    /* GW_OTA_HOST is a build-time dotted quad; parsed without the resolver. */
    if (gw_ota_parse_ipv4(GW_OTA_HOST, sizeof(GW_OTA_HOST) - 1, &target.host_be) != 0 ||
        !gw_ota_host_ok(target.host_be)) {
        printf("gw_ota: GW_OTA_HOST is not a usable IPv4 address\n");
        return;
    }
    target.port = (uint16_t)GW_OTA_PORT;
    target.rollback_test = 0;
    target.cut = 0;
    (void)request(&target, "button", &started);
}

/* ------------------------------------------------------------ listener */

/* Appends s to out (capacity cap, NUL-terminated); returns the new length. */
static size_t append(char *out, size_t cap, size_t len, const char *s)
{
    size_t n = strlen(s);

    if (len >= cap)
        return len;
    if (n > cap - 1 - len)
        n = cap - 1 - len;
    memcpy(out + len, s, n);
    out[len + n] = '\0';
    return len + n;
}

static int send_text(int fd, const char *status, const char *body)
{
    char head[160], digits[11];
    size_t len = 0, body_len = strlen(body), n = sizeof(digits) - 1, v = body_len;

    digits[n] = '\0';
    do {
        digits[--n] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v && n);
    len = append(head, sizeof(head), len, "HTTP/1.0 ");
    len = append(head, sizeof(head), len, status);
    len = append(head, sizeof(head), len, "\r\nContent-Type: text/plain\r\nCache-Control: no-store\r\n"
                 "Connection: close\r\nContent-Length: ");
    len = append(head, sizeof(head), len, digits + n);
    len = append(head, sizeof(head), len, "\r\n\r\n");
    if (len >= sizeof(head) - 1 || send(fd, head, len, 0) != (int)len)
        return -1;
    return send(fd, body, body_len, 0) == (int)body_len ? 0 : -1;
}

/* "board=TYZB1 fw=tyzb1-v1.0 slot=OTA1 confirmed=1 boots=0\n" */
static size_t slot_line(char *out, size_t cap, size_t len)
{
    char boot[32];

    len = append(out, cap, len, running_slot() == GW_OTA_SLOT_A ?
                 "board=" GW_BOARD_ID " fw=" GW_PROV_FW_VERSION " slot=OTA1 " :
                 "board=" GW_BOARD_ID " fw=" GW_PROV_FW_VERSION " slot=OTA2 ");
    if (gw_boot_version_text(boot, sizeof(boot)) < 0)
        boot[0] = '\0';
    len = append(out, cap, len, boot);
    return append(out, cap, len, "\n");
}

static void send_version(int fd)
{
    char body[96];

    (void)slot_line(body, sizeof(body), 0);
    (void)send_text(fd, "200 OK", body);
}

static void send_boot(int fd)
{
    char body[160];

    if (gw_boot_status_text(body, sizeof(body)) < 0)
        (void)send_text(fd, "500 Internal Server Error", "error: boot state\n");
    else
        (void)send_text(fd, "200 OK", body);
}

static void send_status(int fd)
{
    struct gw_ota_status snapshot;
    static char body[512]; /* only the listener task */
    int n;

    taskENTER_CRITICAL();
    snapshot = s_status;
    taskEXIT_CRITICAL();
    n = gw_ota_format_status(body, sizeof(body), &snapshot);
    if (n < 0) {
        (void)send_text(fd, "500 Internal Server Error", "error: status\n");
        return;
    }
    n = (int)slot_line(body, sizeof(body), (size_t)n);
    if (gw_boot_status_text(body + n, sizeof(body) - (size_t)n) < 0) {
        (void)send_text(fd, "500 Internal Server Error", "error: status\n");
        return;
    }
    (void)send_text(fd, "200 OK", body);
}

static void send_wifi(int fd)
{
    char body[256];

    if (gw_prov_wifi_text(body, sizeof(body)) < 0)
        (void)send_text(fd, "500 Internal Server Error", "error: wifi state\n");
    else
        (void)send_text(fd, "200 OK", body);
}

/* Wi-Fi test hooks: the manager decides through the FSM (gw_prov_test). A
 * drop test needs a confirmed image: an image on trial must keep its link. */
static const char *test_name(enum gw_ota_route route)
{
    return route == GW_OTA_ROUTE_AP_OPEN ? "ap/open" :
           route == GW_OTA_ROUTE_AP_CLOSE ? "ap/close" : "wifi/drop-test";
}

static void send_test(int fd, enum gw_ota_route route)
{
    char reply[128];
    int code;

    if (route == GW_OTA_ROUTE_DROP_TEST && !gw_boot_ota_allowed()) {
        (void)send_text(fd, "409 Conflict", "error: running image not confirmed yet\n");
        return;
    }
    /* Logged before the wait for the manager (tyzb1-v1.0), so that a
     * request that never got a reply still shows that it arrived. */
    printf("gw_ota: test %s: requested\n", test_name(route));
    code = gw_prov_test(route == GW_OTA_ROUTE_AP_OPEN ? GW_PROV_TEST_AP_OPEN :
                        route == GW_OTA_ROUTE_AP_CLOSE ? GW_PROV_TEST_AP_CLOSE :
                        GW_PROV_TEST_DROP, reply, sizeof(reply));
    printf("gw_ota: test %s: %s", test_name(route), reply);
    (void)send_text(fd, code == 0 ? "200 OK" : code > 0 ? "409 Conflict" : "500 Internal Server Error",
                    reply);
}

static void handle_client(int fd)
{
    struct timeval timeout = { SERVER_RECV_MS / 1000u, (SERVER_RECV_MS % 1000u) * 1000u };
    struct gw_ota_target target;
    enum gw_ota_route route = GW_OTA_NEED_MORE;
    uint32_t started = gw_now_ms();
    char body[96], where[GW_OTA_TARGET_TEXT];
    size_t len = 0;
    int ok;

    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    while (route == GW_OTA_NEED_MORE && len < sizeof(s_request) &&
           gw_now_ms() - started < SERVER_DEADLINE_MS) {
        int n = recv(fd, s_request + len, sizeof(s_request) - len, 0);

        if (n <= 0)
            break;
        len += (size_t)n;
        route = gw_ota_parse_request(s_request, len, &target);
    }

    switch (route) {
    case GW_OTA_ROUTE_VERSION:
        send_version(fd);
        break;
    case GW_OTA_ROUTE_BOOT:
        send_boot(fd);
        break;
    case GW_OTA_ROUTE_ROLLBACK_TEST:
        /* No auth, like /ota and /reboot. */
        if (gw_boot_arm_rollback_test() == 0)
            (void)send_text(fd, "200 OK", "rollback test armed: this image will not confirm\n");
        else
            (void)send_text(fd, "409 Conflict", "error: the running image is not on trial\n");
        break;
    case GW_OTA_ROUTE_WATCHDOG_TEST:
        if (gw_boot_watchdog_test() == 0)
            (void)send_text(fd, "200 OK", "watchdog test: feeding stopped, reset follows\n");
        else
            (void)send_text(fd, "409 Conflict", "error: watchdog not running\n");
        break;
    case GW_OTA_ROUTE_STATUS:
        send_status(fd);
        break;
    case GW_OTA_ROUTE_WIFI:
        send_wifi(fd);
        break;
    case GW_OTA_ROUTE_AP_OPEN:
    case GW_OTA_ROUTE_AP_CLOSE:
    case GW_OTA_ROUTE_DROP_TEST:
        /* No auth, like /ota and /reboot. */
        send_test(fd, route);
        break;
    case GW_OTA_ROUTE_ZIGBEE_RESET:
        /* The same LAN control policy applies to radio reset. */
        printf("gw_ota: zigbee reset boot=%d flow=%d\n", (int)target.zb_boot, (int)target.zb_flow);
        if (gw_zigbee_reset(target.zb_boot, target.zb_flow) == 0)
            (void)send_text(fd, "200 OK",
                            target.zb_boot ? (target.zb_flow ? "zigbee reset: boot=1 flow=1\n" :
                                                               "zigbee reset: boot=1 flow=0\n") :
                                             (target.zb_flow ? "zigbee reset: boot=0 flow=1\n" :
                                                               "zigbee reset: boot=0 flow=0\n"));
        else
            (void)send_text(fd, "409 Conflict", "error: zigbee UART not open yet\n");
        break;
    case GW_OTA_ROUTE_REBOOT:
        /* No auth. The reset follows after the reply. */
        (void)send_text(fd, "200 OK", "rebooting\n");
        s_reboot_requested = 1;
        break;
    case GW_OTA_ROUTE_OTA:
        (void)gw_ota_format_target(where, sizeof(where), &target);
        switch (request(&target, "HTTP", &ok)) {
        case GW_OTA_START:
            if (ok) {
                size_t n = append(body, sizeof(body), 0, "starting OTA from ");

                n = append(body, sizeof(body), n, where);
                (void)append(body, sizeof(body), n, "\n");
                (void)send_text(fd, "202 Accepted", body);
            } else {
                (void)send_text(fd, "500 Internal Server Error", "error: cannot start OTA task\n");
            }
            break;
        case GW_OTA_BUSY:
            (void)send_text(fd, "409 Conflict", "busy\n");
            break;
        case GW_OTA_UNCONFIRMED:
            (void)send_text(fd, "409 Conflict", "error: running image not confirmed yet\n");
            break;
        default:
            (void)send_text(fd, "503 Service Unavailable", "error: STA not connected\n");
            break;
        }
        break;
    case GW_OTA_ROUTE_NOT_FOUND:
        (void)send_text(fd, "404 Not Found", "not found\n");
        break;
    case GW_OTA_ROUTE_METHOD:
        (void)send_text(fd, "405 Method Not Allowed", "method not allowed\n");
        break;
    case GW_OTA_NEED_MORE:
        (void)send_text(fd, "408 Request Timeout", "timeout\n");
        break;
    default:
        (void)send_text(fd, "400 Bad Request", "bad request\n");
        break;
    }
    memset(s_request, 0, sizeof(s_request));
}

/* Same reset as a completed OTA (ota_platform_reset(): watchdog reset with
 * the KM4 reset flag), about REBOOT_DELAY_MS after the reply was sent. */
static void reboot_now(void)
{
    gateway_diag_event(GW_DIAG_REBOOT_REQUEST, 0);
    printf("gw_ota: reboot requested over HTTP\n");
    vTaskDelay(pdMS_TO_TICKS(REBOOT_DELAY_MS));
    ota_platform_reset();
    for (;;)
        vTaskDelay(pdMS_TO_TICKS(1000));
}

/* Listener on <STA IP>:GW_OTA_LISTEN_PORT only, never 0.0.0.0 (the AP side
 * stays the setup portal's alone). */
static int listen_on(uint32_t ip_be)
{
    struct sockaddr_in address;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int reuse = 1;

    if (fd < 0)
        return -1;
    /* tyzb1-v1.0: every request this server answered ends in TIME_WAIT
     * on <STA IP>:8080 for 2*TCP_MSL (120 s); without SO_REUSEADDR (lwIP
     * SO_REUSE is 1) a rebind after a STA rejoin failed for that long. */
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port = htons(GW_OTA_LISTEN_PORT);
    address.sin_addr.s_addr = ip_be;
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, 1) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* The listener follows the STA address. It is kept while the STA is down
 * (the address is 0) and rebound only when the STA comes back with a
 * different address (tyzb1-v1.0): lwIP leaves a listening socket on its
 * old address across a link loss, so a rejoin with the same DHCP lease
 * serves again at once. */
static void server_task(void *arg)
{
    uint32_t bound = 0, failures = 0;
    int server = -1;

    (void)arg;
    for (;;) {
        struct timeval wait = { 0, SERVER_IDLE_MS * 1000u };
        uint32_t ip = gw_prov_sta_ip();
        fd_set readable;
        int fd;

        if (ip && ip != bound) {
            if (server >= 0)
                close(server);
            bound = 0;
            s_bound_ip = 0;
            server = listen_on(ip);
            if (server >= 0) {
                bound = ip;
                s_bound_ip = ip;
                printf("gw_ota: listening on STA port %d\n", (int)GW_OTA_LISTEN_PORT);
                failures = 0;
            } else {
                if (failures++ % SERVER_REBIND_LOG_EVERY == 0)
                    printf("gw_ota: STA listener failed (%d tries)\n", (int)failures);
                vTaskDelay(pdMS_TO_TICKS(SERVER_REBIND_MS));
                continue;
            }
        }
        if (server < 0) {
            vTaskDelay(pdMS_TO_TICKS(SERVER_IDLE_MS));
            continue;
        }
        FD_ZERO(&readable);
        FD_SET(server, &readable);
        if (select(server + 1, &readable, NULL, NULL, &wait) <= 0)
            continue;
        fd = accept(server, NULL, NULL);
        if (fd < 0)
            continue;
        handle_client(fd);
        close(fd);
        if (s_reboot_requested)
            reboot_now();
    }
}

int gw_ota_listening(void)
{
    uint32_t ip = s_bound_ip;

    return ip != 0 && ip == gw_prov_sta_ip();
}

void gw_ota_start(void)
{
    if (xTaskCreate(server_task, "gw_ota_srv", SERVER_STACK_WORDS, NULL, SERVER_PRIORITY,
                    NULL) != pdPASS)
        printf("gw_ota: listener task create failed\n");
}
