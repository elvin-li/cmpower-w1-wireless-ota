#include "ets_sys.h"
#include "osapi.h"
#include "user_interface.h"
#include "espconn.h"
#include "lwip/tcp.h"
#include "spi_flash.h"
#include "upgrade.h"
#include "mem.h"

#ifndef SERVER_IP_A
#define SERVER_IP_A 192
#endif
#ifndef SERVER_IP_B
#define SERVER_IP_B 168
#endif
#ifndef SERVER_IP_C
#define SERVER_IP_C 1
#endif
#ifndef SERVER_IP_D
#define SERVER_IP_D 100
#endif
#ifndef SERVER_PORT
#define SERVER_PORT 18089
#endif

#define USER2_FLASH_BASE   0x081000U
#define SCRATCH_FLASH_BASE 0x100000U
#define MAX_FW_SIZE        0x07F000U

static os_timer_t g_timer;
static struct espconn g_conn;
static esp_tcp g_tcp;
static uint8_t g_busy = 0;
static uint8_t g_slot = 0;

static uint32_t g_target_base = 0;
static uint32_t g_received = 0;
static uint32_t g_content_len = 0;
static uint32_t g_expected_crc = 0;
static uint8_t  g_has_crc = 0;
static uint16_t g_http_status = 0;
static uint8_t  g_hdr_done = 0;
static uint8_t  g_completed = 0;
static uint32_t g_actual_crc = 0;

static char     g_hdr_buf[1024];
static uint16_t g_hdr_len = 0;

static uint8_t  g_page_buf[4096] __attribute__((aligned(4)));
static uint16_t g_page_pos = 0;
static uint32_t g_write_off = 0;

static void start_download(void);

uint32 ICACHE_FLASH_ATTR user_rf_cal_sector_set(void) {
    return 1019; /* 4MB flash: 0x3fb000 */
}

void ICACHE_FLASH_ATTR user_rf_pre_init(void) {
}

static uint32_t ICACHE_FLASH_ATTR crc32_update(uint32_t crc, const uint8_t *buf, uint32_t len) {
    crc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc >> 1) ^ (0xEDB88320U & -(crc & 1U));
        }
    }
    return ~crc;
}

static uint32_t ICACHE_FLASH_ATTR calc_flash_crc32(uint32_t base, uint32_t total_len) {
    uint32_t crc = 0;
    uint32_t off = 0;
    while (off < total_len) {
        uint32_t chunk = total_len - off;
        if (chunk > sizeof(g_page_buf)) {
            chunk = sizeof(g_page_buf);
        }
        uint32_t aligned = (chunk + 3U) & ~3U;
        spi_flash_read(base + off, (uint32 *)g_page_buf, aligned);
        crc = crc32_update(crc, g_page_buf, chunk);
        off += chunk;
        system_soft_wdt_feed();
    }
    return crc;
}

static void ICACHE_FLASH_ATTR flush_page(uint8_t is_final) {
    if (g_page_pos == 0) {
        return;
    }
    if (!is_final && g_page_pos < sizeof(g_page_buf)) {
        return;
    }
    uint32_t write_len = g_page_pos;
    if (is_final) {
        uint32_t aligned = (write_len + 3U) & ~3U;
        while (write_len < aligned) {
            g_page_buf[write_len++] = 0xFF;
        }
    }
    uint32_t addr = g_target_base + g_write_off;
    if ((addr & 0xFFFU) == 0) {
        spi_flash_erase_sector(addr >> 12);
        system_soft_wdt_feed();
    }
    spi_flash_write(addr, (uint32 *)g_page_buf, write_len);
    g_write_off += g_page_pos;
    g_page_pos = 0;
    system_soft_wdt_feed();
}

static void ICACHE_FLASH_ATTR append_body(const uint8_t *data, uint16_t len) {
    for (uint16_t i = 0; i < len; i++) {
        if (g_received >= MAX_FW_SIZE) {
            return;
        }
        g_page_buf[g_page_pos++] = data[i];
        g_received++;
        if (g_page_pos == sizeof(g_page_buf)) {
            flush_page(0);
        }
    }
}

static uint32_t ICACHE_FLASH_ATTR parse_u32(const char *s) {
    uint32_t v = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s >= '0' && *s <= '9') {
        v = v * 10U + (uint32_t)(*s - '0');
        s++;
    }
    return v;
}

/* Minimal heap for NONOSDK221 (Arduino SDK strips umm_malloc from libmain.a) */
typedef struct blk_hdr {
    uint32_t size;
    struct blk_hdr *next;
} blk_hdr_t;

static uint8_t g_heap[24576] __attribute__((aligned(8)));
static uint32_t g_heap_top = 0;
static blk_hdr_t *g_free_list = NULL;

size_t xPortWantedSizeAlign(size_t sz) {
    return (sz + 7U) & ~7U;
}

void *pvPortMalloc(size_t sz, const char *file, int line) {
    (void)file; (void)line;
    size_t need = xPortWantedSizeAlign(sz);
    if (need == 0) need = 8;
    ets_intr_lock();
    blk_hdr_t **pp = &g_free_list;
    while (*pp) {
        if ((*pp)->size >= need) {
            blk_hdr_t *b = *pp;
            *pp = b->next;
            ets_intr_unlock();
            return (void *)(b + 1);
        }
        pp = &((*pp)->next);
    }
    uint32_t total = (uint32_t)(sizeof(blk_hdr_t) + need);
    if (g_heap_top + total > sizeof(g_heap)) {
        ets_intr_unlock();
        return NULL;
    }
    blk_hdr_t *b = (blk_hdr_t *)(g_heap + g_heap_top);
    g_heap_top += total;
    b->size = (uint32_t)need;
    b->next = NULL;
    ets_intr_unlock();
    return (void *)(b + 1);
}

void *pvPortZalloc(size_t sz, const char *file, int line) {
    void *p = pvPortMalloc(sz, file, line);
    if (p) os_memset(p, 0, sz);
    return p;
}

void vPortFree(void *p, const char *file, int line) {
    (void)file; (void)line;
    if (!p) return;
    ets_intr_lock();
    blk_hdr_t *b = ((blk_hdr_t *)p) - 1;
    b->next = g_free_list;
    g_free_list = b;
    ets_intr_unlock();
}

void *pvPortRealloc(void *p, size_t sz, const char *file, int line) {
    if (!p) return pvPortMalloc(sz, file, line);
    blk_hdr_t *b = ((blk_hdr_t *)p) - 1;
    if (b->size >= sz) return p;
    void *np = pvPortMalloc(sz, file, line);
    if (np) {
        os_memcpy(np, p, b->size);
        vPortFree(p, file, line);
    }
    return np;
}

void *pvPortCalloc(size_t n, size_t sz, const char *file, int line) {
    return pvPortZalloc(n * sz, file, line);
}

size_t xPortGetFreeHeapSize(void) {
    return sizeof(g_heap) - g_heap_top;
}

void *malloc(size_t sz) { return pvPortMalloc(sz, "", 0); }
void *calloc(size_t n, size_t sz) { return pvPortZalloc(n * sz, "", 0); }
void free(void *p) { vPortFree(p, "", 0); }
void *realloc(void *p, size_t sz) { return pvPortRealloc(p, sz, "", 0); }

int puts(const char *s) { (void)s; return 0; }
int printf(const char *fmt, ...) { (void)fmt; return 0; }
unsigned long millis(void) { return system_get_time() / 1000U; }
int settimeofday(const struct timeval *tv, const struct timezone *tz) { (void)tv; (void)tz; return 0; }
void dhcps_start_LWIP2(void) {}

static int ICACHE_FLASH_ATTR parse_hex32(const char *s, uint32_t *out) {
    uint32_t v = 0;
    int digits = 0;
    while (*s == ' ' || *s == '\t') s++;
    while (*s) {
        char c = *s;
        uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
        digits++;
        s++;
    }
    if (digits == 8) {
        *out = v;
        return 1;
    }
    return 0;
}

static const char * ICACHE_FLASH_ATTR find_ci_header(const char *hdr, const char *name) {
    size_t nlen = os_strlen(name);
    for (const char *p = hdr; *p; p++) {
        if (p == hdr || *(p - 1) == '\n') {
            size_t i = 0;
            while (i < nlen && p[i]) {
                char a = p[i];
                char b = name[i];
                if (a >= 'A' && a <= 'Z') a += 32;
                if (b >= 'A' && b <= 'Z') b += 32;
                if (a != b) break;
                i++;
            }
            if (i == nlen) {
                return p + nlen;
            }
        }
    }
    return NULL;
}

static void ICACHE_FLASH_ATTR retry_timer_cb(void *arg) {
    (void)arg;
    if (!g_busy) {
        start_download();
    }
}

static void ICACHE_FLASH_ATTR schedule_retry(void) {
    g_busy = 0;
    os_timer_disarm(&g_timer);
    os_timer_setfn(&g_timer, (os_timer_func_t *)retry_timer_cb, NULL);
    os_timer_arm(&g_timer, 3000, 0);
}

static void ICACHE_FLASH_ATTR finish_timer_cb(void *arg);

static void ICACHE_FLASH_ATTR complete_download(void) {
    if (g_completed) {
        return;
    }
    g_completed = 1;
    flush_page(1);

    if (!g_hdr_done || g_http_status != 200 || g_content_len < 10000 ||
        g_content_len > MAX_FW_SIZE || g_received != g_content_len || !g_has_crc) {
        schedule_retry();
        return;
    }

    g_actual_crc = calc_flash_crc32(g_target_base, g_received);
    if (g_actual_crc != g_expected_crc) {
        schedule_retry();
        return;
    }

    os_timer_disarm(&g_timer);
    os_timer_setfn(&g_timer, (os_timer_func_t *)finish_timer_cb, NULL);
    os_timer_arm(&g_timer, 200, 0);
}

static void ICACHE_FLASH_ATTR tcp_recv_cb(void *arg, char *pdata, unsigned short len) {
    (void)arg;
    if (g_hdr_done) {
        append_body((const uint8_t *)pdata, len);
        if (g_content_len > 0 && g_received >= g_content_len) {
            complete_download();
            espconn_disconnect(&g_conn);
        }
        return;
    }

    for (unsigned short i = 0; i < len; i++) {
        if (g_hdr_len + 1 < sizeof(g_hdr_buf)) {
            g_hdr_buf[g_hdr_len++] = pdata[i];
            g_hdr_buf[g_hdr_len] = '\0';
        }
        if (g_hdr_len >= 4 &&
            g_hdr_buf[g_hdr_len - 4] == '\r' &&
            g_hdr_buf[g_hdr_len - 3] == '\n' &&
            g_hdr_buf[g_hdr_len - 2] == '\r' &&
            g_hdr_buf[g_hdr_len - 1] == '\n') {
            g_hdr_done = 1;
            const char *sp = os_strstr(g_hdr_buf, " ");
            if (sp) {
                g_http_status = (uint16_t)parse_u32(sp + 1);
            }
            const char *cl = find_ci_header(g_hdr_buf, "content-length:");
            if (cl) {
                g_content_len = parse_u32(cl);
            }
            const char *xc = find_ci_header(g_hdr_buf, "x-expected-crc32:");
            if (xc) {
                g_has_crc = (uint8_t)parse_hex32(xc, &g_expected_crc);
            }
            if (i + 1 < len) {
                append_body((const uint8_t *)(pdata + i + 1), len - (i + 1));
            }
            if (g_content_len > 0 && g_received >= g_content_len) {
                complete_download();
                espconn_disconnect(&g_conn);
            }
            return;
        }
    }
}

static void ICACHE_FLASH_ATTR finish_timer_cb(void *arg) {
    (void)arg;
    if (g_slot == UPGRADE_FW_BIN1) {
        system_upgrade_flag_set(UPGRADE_FLAG_FINISH);
        system_upgrade_reboot();
        /* Fallback if system_upgrade_reboot() returns without restarting */
        system_restart();
        return;
    }

    /* Running in user2 (0x081000): safe to copy scratch 0x100000 -> 0x000000 */
    uint32_t sectors = (g_received + 4095U) >> 12;
    for (uint32_t sec = 0; sec < sectors; sec++) {
        spi_flash_read(SCRATCH_FLASH_BASE + (sec << 12), (uint32 *)g_page_buf, 4096);
        spi_flash_erase_sector(sec);
        spi_flash_write(sec << 12, (uint32 *)g_page_buf, 4096);
        system_soft_wdt_feed();
    }

    if (calc_flash_crc32(0x000000U, g_received) == g_expected_crc) {
        system_restart();
    } else {
        schedule_retry();
    }
}

static void ICACHE_FLASH_ATTR tcp_discon_cb(void *arg) {
    (void)arg;
    complete_download();
}

static void ICACHE_FLASH_ATTR tcp_recon_cb(void *arg, sint8 err) {
    (void)arg;
    (void)err;
    schedule_retry();
}

static void ICACHE_FLASH_ATTR tcp_connect_cb(void *arg) {
    struct espconn *pesp = (struct espconn *)arg;
    char req[192];
    const char *path = (g_slot == UPGRADE_FW_BIN1) ? "/stage1_user2.bin" : "/esphome_factory.bin";
    os_sprintf(req,
        "GET %s HTTP/1.0\r\nHost: %d.%d.%d.%d:%d\r\nConnection: close\r\n\r\n",
        path, SERVER_IP_A, SERVER_IP_B, SERVER_IP_C, SERVER_IP_D, SERVER_PORT);
    espconn_send(pesp, (uint8 *)req, os_strlen(req));
}

static void ICACHE_FLASH_ATTR start_download(void) {
    if (wifi_station_get_connect_status() != STATION_GOT_IP) {
        schedule_retry();
        return;
    }

    g_busy = 1;
    g_slot = system_upgrade_userbin_check();
    g_target_base = (g_slot == UPGRADE_FW_BIN1) ? USER2_FLASH_BASE : SCRATCH_FLASH_BASE;
    g_received = 0;
    g_content_len = 0;
    g_expected_crc = 0;
    g_has_crc = 0;
    g_http_status = 0;
    g_hdr_done = 0;
    g_completed = 0;
    g_actual_crc = 0;
    g_hdr_len = 0;
    g_page_pos = 0;
    g_write_off = 0;

    os_memset(&g_conn, 0, sizeof(g_conn));
    os_memset(&g_tcp, 0, sizeof(g_tcp));
    g_conn.type = ESPCONN_TCP;
    g_conn.state = ESPCONN_NONE;
    g_conn.proto.tcp = &g_tcp;
    g_tcp.local_port = espconn_port();
    g_tcp.remote_port = SERVER_PORT;
    g_tcp.remote_ip[0] = SERVER_IP_A;
    g_tcp.remote_ip[1] = SERVER_IP_B;
    g_tcp.remote_ip[2] = SERVER_IP_C;
    g_tcp.remote_ip[3] = SERVER_IP_D;

    espconn_regist_connectcb(&g_conn, tcp_connect_cb);
    espconn_regist_recvcb(&g_conn, tcp_recv_cb);
    espconn_regist_disconcb(&g_conn, tcp_discon_cb);
    espconn_regist_reconcb(&g_conn, tcp_recon_cb);

    if (espconn_connect(&g_conn) != 0) {
        schedule_retry();
    }
}

static err_t ICACHE_FLASH_ATTR rescue_tcp_recv(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (!p) {
        tcp_close(tpcb);
        return ERR_OK;
    }
    char req[64];
    uint16_t copy_len = p->tot_len < sizeof(req) - 1 ? p->tot_len : (uint16_t)(sizeof(req) - 1);
    pbuf_copy_partial(p, req, copy_len, 0);
    req[copy_len] = '\0';
    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    char body[256];
    char resp[384];
    if (os_strncmp(req, "GET /retry", 10) == 0) {
        os_sprintf(body, "retrying\n");
        g_busy = 0;
        os_timer_disarm(&g_timer);
        os_timer_setfn(&g_timer, (os_timer_func_t *)retry_timer_cb, NULL);
        os_timer_arm(&g_timer, 200, 0);
    } else if (os_strncmp(req, "GET /boot2", 10) == 0) {
        os_sprintf(body, "boot2\n");
        system_upgrade_flag_set(UPGRADE_FLAG_FINISH);
        os_timer_disarm(&g_timer);
        os_timer_setfn(&g_timer, (os_timer_func_t *)finish_timer_cb, NULL);
        os_timer_arm(&g_timer, 200, 0);
    } else if (os_strncmp(req, "GET /reboot", 11) == 0) {
        os_sprintf(body, "reboot\n");
        system_restart();
    } else {
        os_sprintf(body,
            "slot=%u boot=%u rx=%u cl=%u exp=%08x act=%08x st=%u busy=%u done=%u\n",
            (unsigned)g_slot,
            (unsigned)system_get_boot_version(),
            (unsigned)g_received,
            (unsigned)g_content_len,
            (unsigned)g_expected_crc,
            (unsigned)g_actual_crc,
            (unsigned)g_http_status,
            (unsigned)g_busy,
            (unsigned)g_completed);
    }

    os_sprintf(resp,
        "HTTP/1.0 200 OK\r\nContent-Type: text/plain\r\nContent-Length: %u\r\nConnection: close\r\n\r\n%s",
        (unsigned)os_strlen(body), body);
    tcp_write(tpcb, resp, os_strlen(resp), TCP_WRITE_FLAG_COPY);
    tcp_output(tpcb);
    tcp_close(tpcb);
    return ERR_OK;
}

static err_t ICACHE_FLASH_ATTR rescue_tcp_accept(void *arg, struct tcp_pcb *newpcb, err_t err) {
    (void)arg;
    (void)err;
    tcp_recv(newpcb, rescue_tcp_recv);
    return ERR_OK;
}

static void ICACHE_FLASH_ATTR start_rescue_http(void) {
    struct tcp_pcb *pcb = tcp_new();
    if (!pcb) return;
    if (tcp_bind(pcb, IP_ADDR_ANY, 80) != ERR_OK) {
        tcp_abort(pcb);
        return;
    }
    pcb = tcp_listen(pcb);
    if (pcb) {
        tcp_accept(pcb, rescue_tcp_accept);
    }
}

static void ICACHE_FLASH_ATTR wait_wifi_cb(void *arg) {
    (void)arg;
    if (wifi_station_get_connect_status() == STATION_GOT_IP) {
        os_timer_disarm(&g_timer);
        start_rescue_http();
        start_download();
    }
}

void ICACHE_FLASH_ATTR user_init(void) {
    wifi_set_opmode_current(STATION_MODE);
    os_timer_disarm(&g_timer);
    os_timer_setfn(&g_timer, (os_timer_func_t *)wait_wifi_cb, NULL);
    os_timer_arm(&g_timer, 1000, 1);
}
