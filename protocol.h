#ifndef SMART_DORM_PROTOCOL_H
#define SMART_DORM_PROTOCOL_H

/*
 * 智慧寝室 —— 自定义二进制通信协议
 * 适用于《Linux网络编程》综合实训
 *
 * 设计要点：
 *   1. 固定 8 字节帧头 + 变长载荷，便于处理 TCP 粘包/半包
 *   2. 魔数校验，过滤噪声数据
 *   3. 累加和校验，检测传输损坏
 *   4. 设备 ID 用 16 字节定长字符串（room1 / room2）
 *
 * 【字节序约定】为便于 C 与 Python 互通，本协议统一使用小端序(Little-Endian)。
 *   x86/ARM 的 PC 与 ESP32 默认均为小端，因此 C 端无需做 htonl 转换。
 */

#include <stdint.h>
#include <string.h>

#define PROTO_MAGIC      0xA5A5   /* 帧头魔数 */
#define PROTO_VERSION    1        /* 协议版本 */
#define DEV_ID_LEN       16       /* 设备ID长度 */
#define HDR_SIZE         8        /* 帧头固定字节数 */

/* ============ 消息类型 ============ */
#define MSG_DISCOVER     1   /* 网关 --广播--> 节点 : 你在线吗？ */
#define MSG_DISCOVER_RSP 2   /* 节点 --单播--> 网关 : 我在，这是我的ID */
#define MSG_REGISTER     3   /* 节点 --TCP--> 网关 : 注册上线 */
#define MSG_REGISTER_ACK 4   /* 网关 --TCP--> 节点 : 注册成功 */
#define MSG_DATA         5   /* 节点 --TCP--> 网关 : 传感器数据上报 */
#define MSG_HEARTBEAT    6   /* 节点 --TCP--> 网关 : 心跳保活 */
#define MSG_CTRL         7   /* 网关 --TCP--> 节点 : 下发控制指令 */
#define MSG_CTRL_ACK     8   /* 节点 --TCP--> 网关 : 控制执行确认 */

/* ============ 帧头 (8字节, 小端) ============ */
typedef struct {
    uint16_t magic;      /* 魔数 0xA5A5 */
    uint8_t  version;    /* 版本 */
    uint8_t  type;       /* 消息类型 MSG_* */
    uint16_t length;     /* 载荷长度(字节) */
    uint16_t checksum;   /* 累加和: 整个包所有字节之和(本字段先置0再算) */
} __attribute__((packed)) ProtoHeader;

/* ============ 数据上报载荷 (23字节) ============ */
typedef struct {
    char     dev_id[DEV_ID_LEN];  /* 设备ID, 如 "room1" */
    int16_t  temp;                /* 温度, 放大10倍: 253 = 25.3℃ */
    uint16_t humidity;            /* 湿度, 放大10倍: 580 = 58.0% */
    uint16_t smoke;               /* 烟雾/气体原始值 0~1023 */
    uint8_t  alarm;               /* 报警标志: 1=超阈值 */
} __attribute__((packed)) DataPayload;

/* ============ 控制指令载荷 (17字节) ============ */
typedef struct {
    char    dev_id[DEV_ID_LEN];  /* 目标设备ID */
    uint8_t ctrl_mask;           /* 位掩码: bit0=风扇 bit1=灯光 bit2=蜂鸣器, 1=开 */
} __attribute__((packed)) CtrlPayload;

/* ============ 工具函数 ============ */

/* 计算累加和校验 */
static inline uint16_t proto_checksum(const uint8_t *buf, int len) {
    uint32_t sum = 0;
    for (int i = 0; i < len; i++) {
        sum += buf[i];
    }
    return (uint16_t)(sum & 0xFFFF);
}

/* 组包: 把 帧头+载荷 填进 out, 返回总字节数 */
static inline int proto_pack(uint8_t *out, uint8_t type,
                             const void *payload, uint16_t plen) {
    ProtoHeader *h = (ProtoHeader *)out;
    h->magic    = PROTO_MAGIC;
    h->version  = PROTO_VERSION;
    h->type     = type;
    h->length   = plen;
    h->checksum = 0;
    if (plen > 0 && payload != NULL) {
        memcpy(out + HDR_SIZE, payload, plen);
    }
    h->checksum = proto_checksum(out, HDR_SIZE + plen);
    return HDR_SIZE + plen;
}

/* 校验一个收到的包是否合法(魔数/版本/长度/校验和) */
static inline int proto_validate(const uint8_t *pkt, int total) {
    if (total < HDR_SIZE) return 0;
    const ProtoHeader *h = (const ProtoHeader *)pkt;
    if (h->magic != PROTO_MAGIC) return 0;
    if (h->version != PROTO_VERSION) return 0;
    if (HDR_SIZE + h->length != total) return 0;

    /* 校验和: 把 checksum 字段当0参与计算 */
    uint16_t recv_cs = h->checksum;
    uint8_t tmp[2048];
    if (total > (int)sizeof(tmp)) return 0;
    memcpy(tmp, pkt, total);
    ((ProtoHeader *)tmp)->checksum = 0;
    return proto_checksum(tmp, total) == recv_cs;
}

#endif /* SMART_DORM_PROTOCOL_H */
