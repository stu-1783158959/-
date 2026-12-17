/*
 * 智慧寝室 —— NodeMCU V3 真实节点程序（room1 / room2 共用一份代码）
 * ============================================================
 * 硬件：NodeMCU V3 开发板（ESP8266 / ESP-12F 模块 / CH340C 串口芯片）
 *
 * 作用：替代 sim_node.py，用真实 DHT11 + MQ-2 采集数据，与 Linux 网关对接。
 * 网关程序 gateway.c 无需任何修改，协议与 protocol.h 逐字节一致。
 *
 * 与 esp32_node.ino 的差异（仅 3 处芯片相关 + 2 处加固）：
 *   1) 头文件 WiFi.h -> ESP8266WiFi.h（WiFiUDP/WiFiClient 都在其中）
 *   2) ADC：ESP8266 是 10 位（0~1023），删掉原来的 >>2，直接匹配网关阈值 600
 *   3) 引脚：改用 NodeMCU 的 D6/D7/D5/A0/D2；两块板接线相同，靠 NODE_ID 区分身份
 *   4) 加固：DHT11 读取等待循环加 yield() 防看门狗；loop 里加 WiFi 掉线重连
 *
 * 零外部库依赖：
 *   - ESP8266WiFi / WiFiUDP / WiFiClient -> esp8266 核心自带
 *   - DHT11 用原生单总线时序读取         -> 不需要装 DHT 库
 *   - MQ-2  用 analogRead(A0) 读 ADC     -> 核心自带
 *   只需 Arduino IDE 安装 esp8266 核心即可编译。
 *
 * 编译选择：工具 -> 开发板 -> esp8266 -> NodeMCU 1.0 (ESP-12E Module)
 *           Flash Size = 4MB (1M FS + 1M OTA), Upload Speed = 115200
 * ============================================================
 */

#include <Arduino.h>
#include <ESP8266WiFi.h>   // WiFiClient（esp8266 核心自带）
#include <WiFiUdp.h>       // WiFiUDP：esp8266 3.x 必须单独 include

/* ==================== 用户必改配置 ==================== */

// 1) 选择本节点身份：1 = room1，2 = room2（两块板各烧一份，分别选 1 和 2）
#define NODE_ID 1

// 2) WiFi 名称和密码（必须 2.4GHz，ESP8266 不支持 5GHz）
const char *WIFI_SSID = "miaomiao";
const char *WIFI_PASS = "3539977299zyk";

// 3) 网关 IP（Ubuntu 虚拟机桥接后的地址；建议给 Ubuntu 配静态 IP 防止变动）
const char *GATEWAY_IP = "192.168.43.116";

/* ==================== 引脚（两块板完全相同，靠 NODE_ID 区分身份） ==================== */
// NodeMCU V3 丝印 -> GPIO：D2=GPIO4  D5=GPIO14  D6=GPIO12  D7=GPIO13  A0=ADC0
// 避开启动敏感脚 D3(GPIO0)/D4(GPIO2)/D8(GPIO15)
#if NODE_ID == 1
  #define DEV_ID       "room1"
#else
  #define DEV_ID       "room2"
#endif

#define PIN_RELAY    12     // D6 -> 1路5V继电器 IN（控制风扇）
#define PIN_LED      4      // D2 -> LED（经220Ω限流）
#define PIN_BUZZER   13     // D7 -> 有源蜂鸣器 +
#define PIN_DHT      14     // D5 -> DHT11 DATA
#define PIN_MQ2      A0     // A0 -> MQ-2 AO（ESP8266 唯一的模拟输入口）

/* ==================== 协议定义（必须与 protocol.h 完全一致，勿改） ==================== */
#define PROTO_MAGIC    0xA5A5
#define PROTO_VERSION  1
#define DEV_ID_LEN     16
#define HDR_SIZE       8

#define MSG_DISCOVER     1
#define MSG_DISCOVER_RSP 2
#define MSG_REGISTER     3
#define MSG_REGISTER_ACK 4
#define MSG_DATA         5
#define MSG_HEARTBEAT    6
#define MSG_CTRL         7
#define MSG_CTRL_ACK     8

#define UDP_DISCOVER_PORT 8888   // 监听网关广播
#define UDP_ACK_PORT      8890   // 应答发往网关此端口
#define TCP_SERVER_PORT   8889   // 网关 TCP 数据服务

#define TEMP_THRESHOLD_X10  300  // 30.0℃
#define SMOKE_THRESHOLD     600  // 烟雾阈值（ESP8266 10位ADC 0~1023，直接匹配）

// 帧头结构（8 字节，小端，packed）
typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t  version;
    uint8_t  type;
    uint16_t length;
    uint16_t checksum;
} ProtoHeader;

// 数据载荷（23 字节）
typedef struct __attribute__((packed)) {
    char     dev_id[DEV_ID_LEN];
    int16_t  temp;        // 放大10倍
    uint16_t humidity;    // 放大10倍
    uint16_t smoke;
    uint8_t  alarm;
} DataPayload;

// 控制载荷（17 字节）
typedef struct __attribute__((packed)) {
    char    dev_id[DEV_ID_LEN];
    uint8_t ctrl_mask;
} CtrlPayload;

/* ==================== 全局对象 ==================== */
WiFiUDP   udp;
WiFiClient tcp;
IPAddress gwIP;

uint8_t  rxBuf[512];
size_t   rxLen = 0;

unsigned long lastReportMs    = 0;
unsigned long lastHeartbeatMs = 0;
int      tick = 0;

float    lastTemp = 0.0f;
float    lastHum  = 0.0f;
uint16_t lastSmoke = 0;

bool     tcpConnected = false;

/* ==================== 协议工具函数（与网关逐字节一致） ==================== */

// 累加和校验（checksum 字段须先置 0）
static uint16_t proto_checksum(const uint8_t *buf, int len) {
    uint32_t sum = 0;
    for (int i = 0; i < len; i++) sum += buf[i];
    return (uint16_t)(sum & 0xFFFF);
}

// 组包：填充 帧头+载荷，返回总字节数
static int proto_pack(uint8_t *out, uint8_t type, const void *payload, uint16_t plen) {
    ProtoHeader *h = (ProtoHeader *)out;
    h->magic    = PROTO_MAGIC;
    h->version  = PROTO_VERSION;
    h->type     = type;
    h->length   = plen;
    h->checksum = 0;
    if (plen > 0 && payload != NULL) memcpy(out + HDR_SIZE, payload, plen);
    h->checksum = proto_checksum(out, HDR_SIZE + plen);
    return HDR_SIZE + plen;
}

// 校验一个完整包
static bool proto_validate(const uint8_t *pkt, int total) {
    if (total < HDR_SIZE) return false;
    ProtoHeader *h = (ProtoHeader *)pkt;
    if (h->magic != PROTO_MAGIC) return false;
    if (h->version != PROTO_VERSION) return false;
    if (HDR_SIZE + h->length != total) return false;
    uint16_t recvCs = h->checksum;
    uint8_t tmp[512];
    if (total > (int)sizeof(tmp)) return false;
    memcpy(tmp, pkt, total);
    ((ProtoHeader *)tmp)->checksum = 0;
    return proto_checksum(tmp, total) == recvCs;
}

/* ==================== 传感器读取（零外部库） ==================== */

// DHT11 单总线读取：成功返回 true，温度/湿度通过引用返回
// ESP8266 注意：等待循环里加 yield()，防止 WiFi 任务饿死触发软件看门狗重启
bool readDHT11(uint8_t pin, float &temperature, float &humidity) {
    uint8_t data[5] = {0};

    // 主机发起始信号：拉低 >=18ms，再拉高 20~40us
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    delay(20);
    digitalWrite(pin, HIGH);
    delayMicroseconds(40);
    pinMode(pin, INPUT_PULLUP);

    // 等 DHT 响应低电平（约80us）
    uint32_t t = micros();
    while (digitalRead(pin) == LOW) { if (micros() - t > 200) return false; yield(); }
    // 等响应高电平结束（约80us）
    t = micros();
    while (digitalRead(pin) == HIGH) { if (micros() - t > 200) return false; yield(); }

    // 读取 40 位数据
    for (int i = 0; i < 40; i++) {
        t = micros();
        while (digitalRead(pin) == LOW) { if (micros() - t > 200) return false; yield(); }
        uint32_t highUs = 0;
        t = micros();
        // 这段不 yield()，避免污染高电平计时；最长 200us，不会触发看门狗
        while (digitalRead(pin) == HIGH) {
            highUs = micros() - t;
            if (highUs > 200) break;
        }
        if (highUs > 50) data[i / 8] |= (1 << (7 - (i % 8)));  // 高电平长=1
    }

    // 校验和
    if (data[4] != (uint8_t)(data[0] + data[1] + data[2] + data[3])) return false;

    humidity    = data[0] + data[1] / 10.0f;
    temperature = data[2] + data[3] / 10.0f;
    return true;
}

// MQ-2 烟雾：ESP8266 A0 是 10 位 ADC（0~1023），直接读即可匹配网关阈值 600
// 注意：NodeMCU 板载分压把 A0 量程扩到约 0~3.3V，MQ-2 AO 高浓度时可能超出，
//       若读数顶死在 1023，请给 AO 串电阻分压或改用 DO 数字脚（见接线说明）。
uint16_t readMQ2(uint8_t pin) {
    return (uint16_t)analogRead(pin);   // 0~1023，不需要 >>2
}

/* ==================== 执行器控制 ==================== */
// ctrl_mask: bit0=风扇(继电器) bit1=灯光(LED) bit2=蜂鸣器
// 若你的继电器/蜂鸣器是低电平触发，把下面的 HIGH/LOW 对调即可
void applyCtrl(uint8_t mask) {
    digitalWrite(PIN_RELAY,  (mask & 0x01) ? HIGH : LOW);
    digitalWrite(PIN_LED,    (mask & 0x02) ? HIGH : LOW);
    digitalWrite(PIN_BUZZER, (mask & 0x04) ? HIGH : LOW);
    Serial.printf("[控制] 执行 mask=0x%02x  风扇:%s 灯光:%s 蜂鸣器:%s\n",
                  mask,
                  (mask & 0x01) ? "开" : "关",
                  (mask & 0x02) ? "开" : "关",
                  (mask & 0x04) ? "开" : "关");
}

/* ==================== UDP 发现处理 ==================== */
void handleUdpDiscovery() {
    int n = udp.parsePacket();
    if (n <= 0) return;

    uint8_t buf[128];
    int len = udp.read(buf, sizeof(buf));
    if (len > 0 && proto_validate(buf, len)) {
        ProtoHeader *h = (ProtoHeader *)buf;
        if (h->type == MSG_DISCOVER) {
            // 应答：把自己的 ID 发到网关的 8890 端口
            uint8_t out[HDR_SIZE + DEV_ID_LEN];
            char id[DEV_ID_LEN] = {0};
            strncpy(id, DEV_ID, DEV_ID_LEN);
            int m = proto_pack(out, MSG_DISCOVER_RSP, id, DEV_ID_LEN);
            udp.beginPacket(gwIP, UDP_ACK_PORT);
            udp.write(out, m);
            udp.endPacket();
            Serial.println("[发现] 应答网关 UDP 广播");
        }
    }
}

/* ==================== 处理 TCP 收到的完整帧 ==================== */
void handleFrame(uint8_t type, const uint8_t *payload, uint16_t plen) {
    if (type == MSG_REGISTER_ACK) {
        Serial.println("[注册] 网关已确认注册");
    } else if (type == MSG_CTRL) {
        if (plen >= sizeof(CtrlPayload)) {
            CtrlPayload cp;
            memcpy(&cp, payload, sizeof(CtrlPayload));
            applyCtrl(cp.ctrl_mask);
            // 回控制确认：把收到的载荷原样发回
            uint8_t out[HDR_SIZE + sizeof(CtrlPayload)];
            int m = proto_pack(out, MSG_CTRL_ACK, &cp, sizeof(CtrlPayload));
            tcp.write(out, m);
        }
    }
}

// 从 rxBuf 拆出完整帧（粘包/半包处理）
void processRx() {
    while (rxLen >= HDR_SIZE) {
        ProtoHeader *h = (ProtoHeader *)rxBuf;
        if (h->magic != PROTO_MAGIC) {   // 魔数错误，滑动1字节重新同步
            memmove(rxBuf, rxBuf + 1, rxLen - 1);
            rxLen--;
            continue;
        }
        size_t frameLen = HDR_SIZE + h->length;
        if (rxLen < frameLen) break;      // 半包，等下次
        if (proto_validate(rxBuf, frameLen)) {
            handleFrame(h->type, rxBuf + HDR_SIZE, h->length);
        }
        memmove(rxBuf, rxBuf + frameLen, rxLen - frameLen);
        rxLen -= frameLen;
    }
}

/* ==================== WiFi 连接 ==================== */
void connectWiFi() {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    Serial.printf("连接 WiFi: %s", WIFI_SSID);
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries < 60) {
        delay(500);
        Serial.print(".");
        yield();
        if (++tries % 20 == 0) Serial.println();
    }
    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("\n[WiFi] 已连接, IP=%s\n", WiFi.localIP().toString().c_str());
    } else {
        Serial.println("\n[WiFi] 连接失败！请检查 SSID/密码，程序将重启。");
        delay(2000);
        ESP.restart();
    }
}

/* ==================== 连接网关 TCP ==================== */
bool connectGateway() {
    tcp.setTimeout(1500);   // 缩短超时，连不上时尽快返回，避免阻塞过久触发看门狗重启
    if (!tcp.connect(GATEWAY_IP, TCP_SERVER_PORT)) return false;
    char id[DEV_ID_LEN] = {0};
    strncpy(id, DEV_ID, DEV_ID_LEN);
    uint8_t out[HDR_SIZE + DEV_ID_LEN];
    int m = proto_pack(out, MSG_REGISTER, id, DEV_ID_LEN);
    tcp.write(out, m);
    Serial.printf("[TCP] 已连接网关 %s:%d, 注册请求已发送\n", GATEWAY_IP, TCP_SERVER_PORT);
    rxLen = 0;
    return true;
}

/* ==================== 上报一次数据 ==================== */
void reportData() {
    if (readDHT11(PIN_DHT, lastTemp, lastHum)) {
        Serial.printf("[传感] DHT11 温度=%.1f℃ 湿度=%.1f%%\n", lastTemp, lastHum);
    } else {
        Serial.println("[传感] DHT11 读取失败，使用上次值");
    }
    lastSmoke = readMQ2(PIN_MQ2);

    int16_t  t10 = (int16_t)(lastTemp * 10);
    uint16_t h10 = (uint16_t)(lastHum * 10);
    uint8_t  alarm = (lastTemp * 10 > TEMP_THRESHOLD_X10 || lastSmoke > SMOKE_THRESHOLD) ? 1 : 0;

    DataPayload d;
    memset(&d, 0, sizeof(d));
    strncpy(d.dev_id, DEV_ID, DEV_ID_LEN);
    d.temp      = t10;
    d.humidity  = h10;
    d.smoke     = lastSmoke;
    d.alarm     = alarm;

    uint8_t out[HDR_SIZE + sizeof(DataPayload)];
    int m = proto_pack(out, MSG_DATA, &d, sizeof(DataPayload));
    tcp.write(out, m);
    Serial.printf("[上报] 温度=%.1f℃ 湿度=%.1f%% 烟雾=%u %s\n",
                  lastTemp, lastHum, lastSmoke, alarm ? "[超阈值]" : "");
}

/* ==================== setup ==================== */
void setup() {
    Serial.begin(115200);
    delay(300);

    pinMode(PIN_RELAY,  OUTPUT);
    pinMode(PIN_LED,    OUTPUT);
    pinMode(PIN_BUZZER, OUTPUT);
    pinMode(PIN_MQ2,    INPUT);
    applyCtrl(0x00);   // 上电先全部关闭

    Serial.println("============================================================");
    Serial.printf(" 智慧寝室 NodeMCU 节点启动: ID=%s\n", DEV_ID);
    Serial.println("============================================================");

    connectWiFi();

    if (!gwIP.fromString(GATEWAY_IP)) {
        Serial.println("[错误] 网关 IP 格式不对，请检查 GATEWAY_IP");
    }

    udp.begin(UDP_DISCOVER_PORT);
    Serial.printf("[UDP] 监听 %d 等待网关广播\n", UDP_DISCOVER_PORT);
    Serial.printf("[配置] 网关 IP = %s:%d\n", GATEWAY_IP, TCP_SERVER_PORT);
}

/* ==================== loop ==================== */
void loop() {
    // ESP8266 加固：WiFi 掉线自动重连
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WiFi] 掉线，正在重连...");
        WiFi.reconnect();
        delay(1000);
        return;
    }

    handleUdpDiscovery();   // 处理 UDP 发现

    // TCP 断线重连
    if (!tcpConnected || !tcp.connected()) {
        tcp.setTimeout(1500);
        if (tcp.connect(GATEWAY_IP, TCP_SERVER_PORT)) {
            char id[DEV_ID_LEN] = {0};
            strncpy(id, DEV_ID, DEV_ID_LEN);
            uint8_t out[HDR_SIZE + DEV_ID_LEN];
            int m = proto_pack(out, MSG_REGISTER, id, DEV_ID_LEN);
            tcp.write(out, m);
            Serial.println("[TCP] 重连网关成功，已重新注册");
            rxLen = 0;
            tcpConnected = true;
            lastReportMs = millis();
        } else {
            delay(2000);
            return;
        }
    }

    // 读取网关下发的控制指令（非阻塞）
    while (tcp.available() > 0 && rxLen < sizeof(rxBuf)) {
        rxBuf[rxLen++] = (uint8_t)tcp.read();
    }
    processRx();

    unsigned long now = millis();

    // 每 2 秒上报一次数据
    if (now - lastReportMs >= 2000) {
        lastReportMs = now;
        reportData();
        tick++;
        // 每 3 轮发一次心跳
        if (tick % 3 == 0) {
            char id[DEV_ID_LEN] = {0};
            strncpy(id, DEV_ID, DEV_ID_LEN);
            uint8_t out[HDR_SIZE + DEV_ID_LEN];
            int m = proto_pack(out, MSG_HEARTBEAT, id, DEV_ID_LEN);
            tcp.write(out, m);
            Serial.println("[心跳] 发送保活");
        }
    }
}
