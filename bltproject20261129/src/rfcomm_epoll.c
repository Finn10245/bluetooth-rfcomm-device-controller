// src/rfcomm_epoll.c
#include "rfcomm_epoll.h"
#include "app_hsm.h"
#include "crc16.h"
#include "log.h"

#include <bluetooth/bluetooth.h>
#include <bluetooth/rfcomm.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

#define RFCOMM_CHANNEL 3
#define RING_SIZE 1024
#define MAX_PAYLOAD_LEN 32

static int epfd = -1;
static int server_sock = -1;
static int client_sock = -1;

/* Byte 級環狀緩衝區 */
static uint8_t rx_ring[RING_SIZE];
static size_t rb_head = 0;  /* 寫入索引 */
static size_t rb_tail = 0;  /* 解析起點索引 */
static size_t rb_count = 0; /* 目前有效 bytes 數 */

static void rb_reset(void)
{
    rb_head = 0;
    rb_tail = 0;
    rb_count = 0;
}

static size_t rb_free_space(void)
{
    return RING_SIZE - rb_count;
}

static void rb_push(const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        if (rb_free_space() == 0) {
            /* 滿了就丟棄最舊 1 byte，避免卡死 */
            rb_tail = (rb_tail + 1) % RING_SIZE;
            rb_count--;
        }
        rx_ring[rb_head] = data[i];
        rb_head = (rb_head + 1) % RING_SIZE;
        rb_count++;
    }
}

/* 讀取相對於 rb_tail 第 offset 個 byte（不移動 rb_tail） */
static uint8_t rb_peek(size_t offset)
{
    return rx_ring[(rb_tail + offset) % RING_SIZE];
}

/* 從 rb_tail 丟棄 n 個 bytes */
static void rb_drop(size_t n)
{
    if (n > rb_count) {
        n = rb_count;
    }
    rb_tail = (rb_tail + n) % RING_SIZE;
    rb_count -= n;
}

/* 從 rb_tail 複製 n 個 bytes 到 dst */
static void rb_copy_out(uint8_t *dst, size_t offset, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        dst[i] = rb_peek(offset + i);
    }
}

static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* 封包格式：
 * [0] 0x55
 * [1] 0xAA
 * [2] LEN (CMD + PAYLOAD 長度，至少為 1)
 * [3] CMD
 * [4..] PAYLOAD
 * [N-2] CRC_LO
 * [N-1] CRC_HI
 */
void rfcomm_send_frame(uint8_t cmd, const uint8_t *payload, uint8_t len)
{
    uint8_t buf[64];
    if (len > MAX_PAYLOAD_LEN) len = MAX_PAYLOAD_LEN;

    buf[0] = 0x55;
    buf[1] = 0xAA;
    buf[2] = (uint8_t)(1 + len);
    buf[3] = cmd;
    if (len > 0 && payload != NULL) {
        memcpy(&buf[4], payload, len);
    }

    size_t crc_len = (size_t)(1 + len);
    uint16_t crc = crc16_modbus(&buf[3], crc_len);

    size_t total = (size_t)(4 + len + 2);
    buf[4 + len] = (uint8_t)(crc & 0xFF);
    buf[5 + len] = (uint8_t)(crc >> 8);

    if (client_sock >= 0) {
        ssize_t w = write(client_sock, buf, total);
        if (w < 0) {
            log_error("[RFCOMM] write failed: %s", strerror(errno));
        } else {
            log_info("[RFCOMM] send frame cmd=0x%02X len=%u (%zd bytes)", cmd, len, w);
        }
    }
}

static void process_rx_ring(void)
{
    while (rb_count >= 6) { /* 最小長度：STX(2) + LEN(1) + CMD(1) + CRC(2) */
        /* 1. 尋找封包標頭 0x55 0xAA */
        if (!(rb_peek(0) == 0x55 && rb_peek(1) == 0xAA)) {
            rb_drop(1);
            continue;
        }

        uint8_t len_field = rb_peek(2); /* CMD + payload 長度 */
        if (len_field < 1 || len_field > (1 + MAX_PAYLOAD_LEN)) {
            log_error("[RFCOMM] invalid len_field=%u, resync", len_field);
            rb_drop(1);
            continue;
        }

        size_t frame_len = 2 + 1 + (size_t)len_field + 2; /* STX(2) + LEN(1) + data + CRC(2) */
        if (frame_len > RING_SIZE) {
            log_error("[RFCOMM] frame_len %zu too large, resync", frame_len);
            rb_drop(1);
            continue;
        }

        /* 2. 尚未收滿完整一包，等下次資料進來 */
        if (rb_count < frame_len) {
            return;
        }

        /* 3. 取出 data (CMD + PAYLOAD) 與 CRC */
        uint8_t data_buf[1 + MAX_PAYLOAD_LEN];
        rb_copy_out(data_buf, 3, len_field);

        uint8_t crc_lo = rb_peek(frame_len - 2);
        uint8_t crc_hi = rb_peek(frame_len - 1);
        uint16_t crc_rx = (uint16_t)crc_lo | ((uint16_t)crc_hi << 8);
        uint16_t crc_calc = crc16_modbus(data_buf, len_field);

        uint8_t cmd = data_buf[0];
        uint8_t payload_len = (uint8_t)(len_field - 1);

        if (crc_rx != crc_calc) {
            log_error("[RFCOMM] CRC error (rx=0x%04X, calc=0x%04X), resync", crc_rx, crc_calc);
            /* 往前推進 1 byte 重新尋找下一個 0x55 0xAA，避免誤跳過真封包 */
            rb_drop(1);
            continue;
        }

        /* 4. CRC 正確，組裝 AppEvent 丟給 HSM */
        AppEvent e;
        memset(&e, 0, sizeof(e));
        e.type = EVT_RX_FRAME;
        e.frame.cmd = cmd;
        e.frame.len = payload_len;
        if (payload_len > 0) {
            memcpy(e.frame.payload, &data_buf[1], payload_len);
        }
        app_hsm_dispatch(&e);

        /* 維持原本行為：收到 HELLO 回傳 HELLO_ACK */
        if (cmd == 0x01) {
            uint8_t dummy = 0;
            rfcomm_send_frame(0x81, &dummy, 1);
        }

        /* 5. 消耗已處理的完整封包 */
        rb_drop(frame_len);
    }
}

int rfcomm_init(void)
{
    epfd = epoll_create1(0);
    if (epfd < 0) {
        perror("epoll_create1");
        return -1;
    }

    server_sock = socket(AF_BLUETOOTH, SOCK_STREAM, BTPROTO_RFCOMM);
    if (server_sock < 0) {
        perror("socket");
        return -1;
    }

    if (set_nonblock(server_sock) < 0) {
        perror("set_nonblock server_sock");
        return -1;
    }

    struct sockaddr_rc loc;
    memset(&loc, 0, sizeof(loc));
    loc.rc_family = AF_BLUETOOTH;
    loc.rc_bdaddr = *BDADDR_ANY;
    loc.rc_channel = RFCOMM_CHANNEL;

    if (bind(server_sock, (struct sockaddr *)&loc, sizeof(loc)) < 0) {
        perror("bind");
        return -1;
    }

    if (listen(server_sock, 1) < 0) {
        perror("listen");
        return -1;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.fd = server_sock;

    if (epoll_ctl(epfd, EPOLL_CTL_ADD, server_sock, &ev) < 0) {
        perror("epoll_ctl ADD server_sock");
        return -1;
    }

    rb_reset();
    log_info("[RFCOMM] Listening on channel %d (epoll)...", RFCOMM_CHANNEL);
    return 0;
}

int rfcomm_poll(void)
{
    struct epoll_event events[4];
    int n = epoll_wait(epfd, events, 4, 50);
    if (n < 0) {
        if (errno == EINTR) return 0;
        perror("epoll_wait");
        return -1;
    }

    for (int i = 0; i < n; i++) {
        int fd = events[i].data.fd;

        if (fd == server_sock) {
            struct sockaddr_rc rem;
            socklen_t opt = sizeof(rem);
            memset(&rem, 0, sizeof(rem));

            int cs = accept(server_sock, (struct sockaddr *)&rem, &opt);
            if (cs >= 0) {
                if (set_nonblock(cs) < 0) {
                    perror("set_nonblock client_sock");
                    close(cs);
                    continue;
                }

                /* 若已有舊連線，先清理 */
                if (client_sock >= 0) {
                    epoll_ctl(epfd, EPOLL_CTL_DEL, client_sock, NULL);
                    close(client_sock);
                    client_sock = -1;
                }

                struct epoll_event ev;
                memset(&ev, 0, sizeof(ev));
                ev.events = EPOLLIN;
                ev.data.fd = cs;
                epoll_ctl(epfd, EPOLL_CTL_ADD, cs, &ev);

                client_sock = cs;
                rb_reset();

                char addr[18];
                ba2str(&rem.rc_bdaddr, addr);
                log_info("[RFCOMM] Client connected: %s", addr);

                AppEvent e;
                memset(&e, 0, sizeof(e));
                e.type = EVT_LINK_UP;
                app_hsm_dispatch(&e);
            }
        }
        else if (fd == client_sock) {
            uint8_t buf[256];

            while (1) {
                ssize_t r = read(client_sock, buf, sizeof(buf));
                if (r > 0) {
                    printf("[RAW] ");
                    for (ssize_t k = 0; k < r; k++) {
                        printf("%02X ", buf[k]);
                    }
                    printf("\n");

                    if (rb_free_space() < (size_t)r) {
                        log_error("[RFCOMM] Ring buffer nearly full (count=%zu, r=%zd), resyncing",
                                  rb_count, r);
                    }
                    rb_push(buf, (size_t)r);
                    process_rx_ring();
                }
                else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    /* 這批 non-blocking 資料已讀完 */
                    break;
                }
                else {
                    /* r == 0（對端正常關閉）或真正的讀取錯誤 */
                    if (r < 0) {
                        log_error("[RFCOMM] read error: %s", strerror(errno));
                    } else {
                        log_info("[RFCOMM] Client disconnected");
                    }

                    epoll_ctl(epfd, EPOLL_CTL_DEL, client_sock, NULL);
                    close(client_sock);
                    client_sock = -1;
                    rb_reset();

                    AppEvent e;
                    memset(&e, 0, sizeof(e));
                    e.type = EVT_LINK_DOWN;
                    app_hsm_dispatch(&e);
                    break;
                }
            }
        }
    }

    return 0;
}

void rfcomm_close(void)
{
    if (client_sock >= 0) {
        close(client_sock);
        client_sock = -1;
    }
    if (server_sock >= 0) {
        close(server_sock);
        server_sock = -1;
    }
    if (epfd >= 0) {
        close(epfd);
        epfd = -1;
    }
    rb_reset();
}
