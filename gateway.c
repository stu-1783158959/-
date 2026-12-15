/*
 * 智慧寝室 —— Linux 物联网网关
 * ============================================================
 * 功能覆盖实训六综合项目硬性要求：
 *   [1] UDP 广播设备自动发现
 *   [2] epoll 并发网关（单线程管理多连接）
 *   [3] 自定义二进制通信协议（见 protocol.h）
 *   [4] 心跳保活 + 断线检测
 *   [5] 处理 TCP 粘包/半包（缓冲区 + 帧头 length 组包）
 *   [6] SQLite 数据持久化存储
 *   [7] 温湿度/烟雾阈值判断 + 下发控制指令
 *
 * 编译: gcc gateway.c -o gateway -lsqlite3 -Wall
 * 运行: ./gateway
 * ============================================================
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <sqlite3.h>
#include "protocol.h"

/* ================= 配置 ================= */
#define UDP_DISCOVER_PORT   8888    /* UDP 广播目标端口(节点监听) */
#define UDP_ACK_PORT        8890    /* 网关绑定此端口接收节点应答 */
#define TCP_SERVER_PORT     8889    /* TCP 数据服务端口 */
#define MAX_EVENTS          64
#define LISTEN_BACKLOG      16
#define BUF_SIZE            2048
#define HEARTBEAT_TIMEOUT   15      /* 超过15秒无心跳则判定离线 */
#define DISCOVER_INTERVAL   5       /* 每5秒广播一次发现 */
#define CHECK_INTERVAL      3       /* 每3秒检查一次心跳 */

/* 阈值(对应 DataPayload 放大10倍的表示) */
#define TEMP_THRESHOLD_X10   300    /* 30.0℃ */
#define SMOKE_THRESHOLD      600    /* 烟雾值 > 600 报警 */

/* ================= 数据结构 ================= */
typedef struct {
    int     fd;
    char    dev_id[DEV_ID_LEN];
    int     online;
    time_t  last_heartbeat;
    uint8_t rxbuf[BUF_SIZE];   /* 粘包/半包接收缓冲区 */
    int     rxlen;              /* 当前缓冲有效字节数 */
} Client;

static Client clients[MAX_EVENTS];
static sqlite3 *g_db = NULL;
static int g_epfd = -1;

/* ================= 工具函数 ================= */
static const char *msg_type_name(uint8_t t) {
    switch (t) {
        case MSG_DISCOVER:     return "DISCOVER";
        case MSG_DISCOVER_RSP: return "DISCOVER_RSP";
        case MSG_REGISTER:     return "REGISTER";
        case MSG_REGISTER_ACK: return "REGISTER_ACK";
        case MSG_DATA:         return "DATA";
        case MSG_HEARTBEAT:    return "HEARTBEAT";
        case MSG_CTRL:         return "CTRL";
        case MSG_CTRL_ACK:     return "CTRL_ACK";
        default:               return "UNKNOWN";
    }
}

static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static int find_client_by_fd(int fd) {
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (clients[i].fd == fd) return i;
    }
    return -1;
}

static int find_client_by_id(const char *id) {
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (clients[i].online && strcmp(clients[i].dev_id, id) == 0) return i;
    }
    return -1;
}

static int add_client(int fd) {
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (clients[i].fd == -1) {
            memset(&clients[i], 0, sizeof(Client));
            clients[i].fd = fd;
            clients[i].online = 0;
            clients[i].last_heartbeat = time(NULL);
            return i;
        }
    }
    return -1;
}

static void remove_client(int idx) {
    if (idx < 0) return;
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = clients[idx].fd;
    epoll_ctl(g_epfd, EPOLL_CTL_DEL, clients[idx].fd, &ev);
    close(clients[idx].fd);
    printf("  [断开] 设备 %s 已离线 (fd=%d)\n",
           clients[idx].dev_id[0] ? clients[idx].dev_id : "未注册", clients[idx].fd);
    clients[idx].fd = -1;
    clients[idx].online = 0;
}

static int send_all(int fd, const uint8_t *buf, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += n;
    }
    return 0;
}

/* ================= SQLite ================= */
static int db_init(void) {
    if (sqlite3_open("gateway.db", &g_db) != SQLITE_OK) {
        fprintf(stderr, "[DB] 打开失败: %s\n", sqlite3_errmsg(g_db));
        return -1;
    }
    const char *sql_dev =
        "CREATE TABLE IF NOT EXISTS devices ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "dev_id TEXT UNIQUE,"
        "first_seen TEXT DEFAULT CURRENT_TIMESTAMP,"
        "last_seen TEXT);";
    const char *sql_data =
        "CREATE TABLE IF NOT EXISTS sensor_data ("
        "id INTEGER PRIMARY KEY AUTOINCREMENT,"
        "dev_id TEXT NOT NULL,"
        "temp REAL,"
        "humidity REAL,"
        "smoke INTEGER,"
        "alarm INTEGER,"
        "ts TEXT DEFAULT CURRENT_TIMESTAMP);";
    char *err = NULL;
    sqlite3_exec(g_db, sql_dev, NULL, NULL, &err);
    if (err) { fprintf(stderr, "[DB] %s\n", err); sqlite3_free(err); err = NULL; }
    sqlite3_exec(g_db, sql_data, NULL, NULL, &err);
    if (err) { fprintf(stderr, "[DB] %s\n", err); sqlite3_free(err); err = NULL; }
    printf("[DB] gateway.db 初始化完成 (表: devices, sensor_data)\n");
    return 0;
}

static void db_upsert_device(const char *dev_id) {
    char sql[256];
    snprintf(sql, sizeof(sql),
             "INSERT INTO devices(dev_id, last_seen) VALUES('%s', CURRENT_TIMESTAMP) "
             "ON CONFLICT(dev_id) DO UPDATE SET last_seen=CURRENT_TIMESTAMP;",
             dev_id);
    sqlite3_exec(g_db, sql, NULL, NULL, NULL);
}

static void db_insert_data(const char *dev_id, float temp, float hum,
                           int smoke, int alarm) {
    char sql[512];
    snprintf(sql, sizeof(sql),
             "INSERT INTO sensor_data(dev_id,temp,humidity,smoke,alarm) "
             "VALUES('%s', %.1f, %.1f, %d, %d);",
             dev_id, temp, hum, smoke, alarm);
    if (sqlite3_exec(g_db, sql, NULL, NULL, NULL) != SQLITE_OK) {
        fprintf(stderr, "[DB] 插入失败: %s\n", sqlite3_errmsg(g_db));
    }
}

/* ================= 业务: 处理一个完整报文 ================= */
static void handle_packet(Client *c, const uint8_t *pkt, int total,
                          int udp_fd, struct sockaddr_in *peer, socklen_t peerlen) {
    ProtoHeader *h = (ProtoHeader *)pkt;
    uint8_t type = h->type;
    const uint8_t *payload = pkt + HDR_SIZE;
    printf("[收包] %-13s 来自 %s (%d字节)\n",
           msg_type_name(type), c->dev_id[0] ? c->dev_id : "未知", total);

    switch (type) {

        /* ---- UDP 发现应答: 节点报告自己的ID ---- */
        case MSG_DISCOVER_RSP: {
            char id[DEV_ID_LEN + 1] = {0};
            memcpy(id, payload, DEV_ID_LEN);
            id[DEV_ID_LEN] = '\0';
            printf("  [发现] 设备上线: %s (来自 %s)\n", id, inet_ntoa(peer->sin_addr));
            /* 回一个确认, 让节点知道网关已收到 */
            uint8_t out[HDR_SIZE + DEV_ID_LEN];
            int n = proto_pack(out, MSG_DISCOVER, payload, DEV_ID_LEN);
            sendto(udp_fd, out, n, 0, (struct sockaddr *)peer, peerlen);
            break;
        }

        /* ---- TCP 注册 ---- */
        case MSG_REGISTER: {
            char id[DEV_ID_LEN + 1] = {0};
            memcpy(id, payload, DEV_ID_LEN);
            id[DEV_ID_LEN] = '\0';
            strncpy(c->dev_id, id, DEV_ID_LEN);
            c->online = 1;
            c->last_heartbeat = time(NULL);
            db_upsert_device(id);
            printf("  [注册] 节点 %s 注册成功\n", id);
            uint8_t out[HDR_SIZE + DEV_ID_LEN];
            int n = proto_pack(out, MSG_REGISTER_ACK, payload, DEV_ID_LEN);
            send_all(c->fd, out, n);
            break;
        }

        /* ---- 传感器数据 ---- */
        case MSG_DATA: {
            DataPayload d;
            memcpy(&d, payload, sizeof(DataPayload));
            char id[DEV_ID_LEN + 1] = {0};
            memcpy(id, d.dev_id, DEV_ID_LEN);
            id[DEV_ID_LEN] = '\0';
            float temp = d.temp / 10.0f;
            float hum  = d.humidity / 10.0f;
            printf("  [数据] %s 温度=%.1f℃ 湿度=%.1f%% 烟雾=%u 报警=%u\n",
                   id, temp, hum, d.smoke, d.alarm);
            c->last_heartbeat = time(NULL);
            db_insert_data(id, temp, hum, d.smoke, d.alarm);

            /* 阈值判断 -> 下发控制 */
            uint8_t mask = 0;
            int triggered = 0;
            if (d.temp > TEMP_THRESHOLD_X10) {
                mask |= 0x01;   /* 开风扇 */
                triggered = 1;
                printf("  [阈值] 温度 %.1f℃ 超阈值 -> 开风扇\n", temp);
            }
            if (d.smoke > SMOKE_THRESHOLD) {
                mask |= 0x04;   /* 鸣蜂鸣器 */
                triggered = 1;
                printf("  [阈值] 烟雾 %u 超阈值 -> 蜂鸣器报警\n", d.smoke);
            }
            if (triggered) {
                CtrlPayload cp;
                memset(&cp, 0, sizeof(cp));
                memcpy(cp.dev_id, d.dev_id, DEV_ID_LEN);
                cp.ctrl_mask = mask;
                uint8_t out[HDR_SIZE + sizeof(CtrlPayload)];
                int n = proto_pack(out, MSG_CTRL, &cp, sizeof(CtrlPayload));
                if (send_all(c->fd, out, n) == 0) {
                    printf("  [控制] 已向 %s 下发指令 mask=0x%02x\n", id, mask);
                }
            }
            break;
        }

        /* ---- 心跳 ---- */
        case MSG_HEARTBEAT: {
            c->last_heartbeat = time(NULL);
            printf("  [心跳] %s 保活更新\n", c->dev_id);
            break;
        }

        /* ---- 控制确认 ---- */
        case MSG_CTRL_ACK:
            printf("  [确认] %s 已执行控制指令\n", c->dev_id);
            break;

        default:
            printf("  [警告] 未识别的消息类型: %u\n", type);
            break;
    }
}

/* ================= 处理 TCP 读事件(粘包/半包核心) ================= */
static void handle_tcp_read(int fd, int udp_fd) {
    int idx = find_client_by_fd(fd);
    if (idx < 0) return;
    Client *c = &clients[idx];

    uint8_t buf[BUF_SIZE];
    int n = recv(fd, buf, sizeof(buf), 0);

    if (n == 0) {
        remove_client(idx);
        return;
    }
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN) return;
        remove_client(idx);
        return;
    }

    /* 1) 先追加到缓冲区 —— 解决半包: 数据不够一帧时先存着 */
    if (c->rxlen + n > BUF_SIZE) {
        fprintf(stderr, "[警告] 缓冲区溢出, 丢弃该连接数据\n");
        c->rxlen = 0;
        return;
    }
    memcpy(c->rxbuf + c->rxlen, buf, n);
    c->rxlen += n;

    /* 2) 循环按帧头 length 拆包 —— 解决粘包: 一次收到多帧逐个处理 */
    while (c->rxlen >= HDR_SIZE) {
        ProtoHeader *h = (ProtoHeader *)c->rxbuf;
        if (h->magic != PROTO_MAGIC) {
            /* 魔数错误, 丢弃1字节重新同步 */
            memmove(c->rxbuf, c->rxbuf + 1, c->rxlen - 1);
            c->rxlen--;
            continue;
        }
        int framelen = HDR_SIZE + h->length;
        if (framelen > BUF_SIZE) {
            c->rxlen = 0;
            break;
        }
        if (c->rxlen < framelen) {
            break;   /* 半包: 等下次数据到齐 */
        }
        /* 一帧完整, 校验并处理 */
        if (proto_validate(c->rxbuf, framelen)) {
            struct sockaddr_in dummy_peer;
            memset(&dummy_peer, 0, sizeof(dummy_peer));
            handle_packet(c, c->rxbuf, framelen, udp_fd, &dummy_peer, 0);
        } else {
            printf("  [警告] 校验和错误, 丢弃一帧\n");
        }
        /* 移走已处理的帧 */
        memmove(c->rxbuf, c->rxbuf + framelen, c->rxlen - framelen);
        c->rxlen -= framelen;
    }
}

/* ================= 定时任务: 广播发现 + 心跳检测 ================= */
static void do_discover_broadcast(int udp_fd) {
    uint8_t out[HDR_SIZE];
    int len = proto_pack(out, MSG_DISCOVER, NULL, 0);
    struct sockaddr_in bcast;
    memset(&bcast, 0, sizeof(bcast));
    bcast.sin_family = AF_INET;
    bcast.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    bcast.sin_port = htons(UDP_DISCOVER_PORT);
    sendto(udp_fd, out, len, 0, (struct sockaddr *)&bcast, sizeof(bcast));
}

static void check_heartbeats(void) {
    time_t now = time(NULL);
    for (int i = 0; i < MAX_EVENTS; i++) {
        if (clients[i].fd != -1 && clients[i].online &&
            (now - clients[i].last_heartbeat) > HEARTBEAT_TIMEOUT) {
            printf("  [超时] 设备 %s 超过 %d 秒无心跳, 判定离线\n",
                   clients[i].dev_id, HEARTBEAT_TIMEOUT);
            remove_client(i);
        }
    }
}

/* ================= 主程序 ================= */
int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);   /* 行缓冲, 日志实时输出 */
    printf("============================================================\n");
    printf(" 智慧寝室 Linux 网关  |  UDP广播=%d  应答端口=%d  TCP数据=%d\n",
           UDP_DISCOVER_PORT, UDP_ACK_PORT, TCP_SERVER_PORT);
    printf(" 阈值: 温度>%.1f℃ 或 烟雾>%d 触发控制\n",
           TEMP_THRESHOLD_X10 / 10.0f, SMOKE_THRESHOLD);
    printf("============================================================\n");

    for (int i = 0; i < MAX_EVENTS; i++) clients[i].fd = -1;

    if (db_init() != 0) return 1;

    /* ---- UDP socket: 设备发现 ---- */
    int udp_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int broadcast = 1;
    setsockopt(udp_fd, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
    struct sockaddr_in udp_addr;
    memset(&udp_addr, 0, sizeof(udp_addr));
    udp_addr.sin_family = AF_INET;
    udp_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    udp_addr.sin_port = htons(UDP_ACK_PORT);   /* 绑定应答端口, 避免与节点监听的8888冲突 */
    if (bind(udp_fd, (struct sockaddr *)&udp_addr, sizeof(udp_addr)) < 0) {
        perror("[UDP] bind失败"); return 1;
    }
    set_nonblocking(udp_fd);

    /* ---- TCP socket: 数据服务 ---- */
    int tcp_fd = socket(AF_INET, SOCK_STREAM, 0);
    int reuse = 1;
    setsockopt(tcp_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in tcp_addr;
    memset(&tcp_addr, 0, sizeof(tcp_addr));
    tcp_addr.sin_family = AF_INET;
    tcp_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    tcp_addr.sin_port = htons(TCP_SERVER_PORT);
    if (bind(tcp_fd, (struct sockaddr *)&tcp_addr, sizeof(tcp_addr)) < 0) {
        perror("[TCP] bind失败"); return 1;
    }
    listen(tcp_fd, LISTEN_BACKLOG);
    set_nonblocking(tcp_fd);
    printf("[网络] UDP广播->%d, 应答监听%d / TCP监听%d 已就绪\n\n",
           UDP_DISCOVER_PORT, UDP_ACK_PORT, TCP_SERVER_PORT);

    /* ---- epoll ---- */
    g_epfd = epoll_create1(0);
    struct epoll_event ev, events[MAX_EVENTS];
    ev.events = EPOLLIN;
    ev.data.fd = udp_fd;
    epoll_ctl(g_epfd, EPOLL_CTL_ADD, udp_fd, &ev);
    ev.events = EPOLLIN;
    ev.data.fd = tcp_fd;
    epoll_ctl(g_epfd, EPOLL_CTL_ADD, tcp_fd, &ev);

    time_t last_discover = 0;
    time_t last_check = 0;

    while (1) {
        int nfds = epoll_wait(g_epfd, events, MAX_EVENTS, 500);  /* 500ms超时 */
        time_t now = time(NULL);

        /* 定时: 广播发现 */
        if (now - last_discover >= DISCOVER_INTERVAL) {
            do_discover_broadcast(udp_fd);
            last_discover = now;
        }
        /* 定时: 心跳检测 */
        if (now - last_check >= CHECK_INTERVAL) {
            check_heartbeats();
            last_check = now;
        }

        for (int i = 0; i < nfds; i++) {
            int fd = events[i].data.fd;

            if (fd == udp_fd) {
                /* UDP 收到节点应答 */
                uint8_t buf[BUF_SIZE];
                struct sockaddr_in peer;
                socklen_t peerlen = sizeof(peer);
                int n = recvfrom(udp_fd, buf, sizeof(buf), 0,
                                 (struct sockaddr *)&peer, &peerlen);
                if (n > 0 && proto_validate(buf, n)) {
                    ProtoHeader *h = (ProtoHeader *)buf;
                    if (h->type == MSG_DISCOVER_RSP) {
                        Client tmp;
                        memset(&tmp, 0, sizeof(tmp));
                        handle_packet(&tmp, buf, n, udp_fd, &peer, peerlen);
                    }
                }
            } else if (fd == tcp_fd) {
                /* 新连接 */
                while (1) {
                    int cfd = accept(tcp_fd, NULL, NULL);
                    if (cfd < 0) {
                        if (errno == EINTR) continue;
                        break;
                    }
                    set_nonblocking(cfd);
                    if (add_client(cfd) < 0) {
                        close(cfd);
                        continue;
                    }
                    ev.events = EPOLLIN;
                    ev.data.fd = cfd;
                    epoll_ctl(g_epfd, EPOLL_CTL_ADD, cfd, &ev);
                    printf("[连接] 新客户端 fd=%d\n", cfd);
                }
            } else {
                /* 已连接客户端的数据 */
                handle_tcp_read(fd, udp_fd);
            }
        }
    }

    sqlite3_close(g_db);
    close(tcp_fd);
    close(udp_fd);
    close(g_epfd);
    return 0;
}
