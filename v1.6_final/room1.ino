#include <Arduino.h>
#include <ESP8266WiFi.h>   // WiFi / WiFiClient
#include <WiFiUdp.h>       // WiFiUDP：esp8266 核心需单独引入（不含在 ESP8266WiFi.h 内）

/* ==================== 用户必改配置 ==================== */

// 1) 选择本节点身份：1 = room1，2 = room2（两块板各烧一份，分别选 1 和 2）
#define NODE_ID 1

// 2) WiFi 名称和密码（必须 2.4GHz，ESP8266 不支持 5GHz）
const char *WIFI_SSID = "miaomiao";
const char *WIFI_PASS = "3539977299zyk";

// 3) 网关 IP
const char *GATEWAY_IP = "192.168.43.11";


/* ==================== 引脚（两块板完全相同，靠 NODE_ID 区分身份） ==================== */
#if NODE_ID == 1
  #define DEV_ID       "room1"
#else
  #define DEV_ID       "room2"
#endif

#define PIN_RELAY    12     // D6 -> 1路5V继电器 IN（控制风扇）
#define PIN_LED      4      // D2 -> LED（经220Ω限流）
#define PIN_BUZZER   13     // D7 -> 有源蜂鸣器模块 IN（低电平触发）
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

/* ==================== 阈值与联动参数 ==================== */
#define TEMP_THRESHOLD_X10  300  // 温度报警阈值：30.0℃（放大10倍）

// ★ 烟雾：相对清新基线的增量判断（自适应基线漂移，实测喷气增量 260~330）
#define SMOKE_RISE_THRESHOLD  60    // 增量 >60 报警
#define SMOKE_RISE_HYST       20    // 增量 ≤40 解除

// MQ-2 上电自动校准：前 15 次采样（约 30 秒）取后 5 次均值作清新空气基线
#define MQ2_CALIB_SAMPLES   15
#define MQ2_CALIB_TAIL      5
#define MQ2_BASELINE_DEFAULT 600  // 校准完成前的兜底基线

// 滞回：报警后要降到阈值以下这么多才解除，防止临界点反复开关
#define TEMP_HYST_X10       20   // 温度回差 2.0℃ → 28.0℃ 以下才解除

// 报警联动掩码：bit0 风扇 + bit1 灯 + bit2 蜂鸣器 = 0x07
#define ALARM_MASK          0x07

// 蜂鸣器为低电平触发模块：IN=LOW 响、HIGH 停
#define BUZZER_ACTIVE_HIGH  0

// ★ 继电器触发电平（风扇）：实测"下发开→不转、下发关→转"，说明模块是低电平触发。
//   1 = 低电平触发：IN=LOW 吸合(风扇转)、HIGH 断开(风扇停)  ← 当前设置
//   0 = 高电平触发：IN=HIGH 吸合(风扇转)、LOW 断开(风扇停)
#define RELAY_ACTIVE_LOW    1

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

// ★ 控制分层：手动期望状态 + 当前报警状态，二者互不干扰
static uint8_t g_manualMask  = 0x00;   // 网页/网关手动下发的期望状态（无报警时生效）
static bool    g_alarmState  = false;  // 当前是否处于报警状态（带滞回）
static bool    g_outputInit  = false;  // 输出是否已初始化

// ★ MQ-2 清新基线自学习状态
static int  mq2CalibCount = 0;
static int  mq2CalibSum   = 0;
static int  mq2CalibTail  = 0;
static int  mq2Baseline   = MQ2_BASELINE_DEFAULT;
static bool mq2Calibrated = false;
static bool mq2WarmupPrinted = false;

/* ==================== 协议工具函数 ==================== */
static uint16_t proto_checksum(const uint8_t *buf, int len) {
    uint32_t sum = 0;
    for (int i = 0; i < len; i++) sum += buf[i];
    return (uint16_t)(sum & 0xFFFF);
}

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

/* ==================== 传感器读取 ==================== */
// ★ 关键修复：DHT11 单总线时序只有几十微秒，原来的循环里调用 yield() 会把 CPU
//   交给 WiFi 任务几十~几百微秒，足以让 0(26µs) 被读成 1(70µs)，于是读出 45℃ 这种
//   离谱值、或校验失败。整个读取只有几毫秒，关键段内不 yield， WiFi 不会受影响。
bool readDHT11(uint8_t pin, float &temperature, float &humidity) {
    uint8_t data[5] = {0};

    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    delay(20);
    digitalWrite(pin, HIGH);
    delayMicroseconds(40);
    pinMode(pin, INPUT_PULLUP);
    delayMicroseconds(10);

    // DHT 响应：先低约 80µs，再高约 80µs（关键段，不 yield）
    uint32_t t = micros();
    while (digitalRead(pin) == LOW) { if (micros() - t > 120) return false; }
    t = micros();
    while (digitalRead(pin) == HIGH) { if (micros() - t > 120) return false; }

    for (int i = 0; i < 40; i++) {
        t = micros();
        while (digitalRead(pin) == LOW) { if (micros() - t > 120) return false; }  // 每 bit 起始低电平 50µs
        uint32_t highUs = 0;
        t = micros();
        while (digitalRead(pin) == HIGH) {
            highUs = micros() - t;
            if (highUs > 120) break;
        }
        if (highUs > 50) data[i / 8] |= (1 << (7 - (i % 8)));  // 26µs=0, 70µs=1
    }

    if (data[4] != (uint8_t)(data[0] + data[1] + data[2] + data[3])) return false;

    float h  = data[0] + data[1] / 10.0f;
    float tc = data[2] + data[3] / 10.0f;

    // ★ 合理性校验：挡住离谱误读（如 0℃ 或 100℃）。
    //   上限放宽到 60℃：用打火机做温度联动演示时 DHT11 会被真实烤到 40~50℃，
    //   这属于真实升温，不能当误读挡掉，否则温度>30℃ 的联动就演示不出来。
    if (tc < -10.0f || tc > 60.0f) return false;
    if (h  < 0.0f   || h  > 100.0f) return false;

    humidity    = h;
    temperature = tc;
    return true;
}

// MQ-2：返回原始 ADC 值（0~1023）用于上报显示真实数值；
//   同时在前 15 次采样自学习清新空气基线，报警判定改用"相对基线的增量"（见 checkAlarm）。
//   这样无论基线随环境漂到 532 还是 633，喷酒精的上升量都能被可靠识别。
uint16_t readMQ2(uint8_t pin) {
    int raw = analogRead(pin);

    // 上电预热 90 秒后再校准基线：冷启动时读数极低且不稳定，立即校准会把基线定错。
    if (millis() < 90000UL) {
        if (!mq2WarmupPrinted) {
            Serial.printf("[MQ2] 预热中(90秒)，当前原始=%d，期间不校准基线\n", raw);
            mq2WarmupPrinted = true;
        }
        return (uint16_t)raw;
    }

    if (!mq2Calibrated) {
        mq2CalibCount++;
        mq2CalibSum += raw;
        if (mq2CalibCount > MQ2_CALIB_SAMPLES - MQ2_CALIB_TAIL) mq2CalibTail += raw;

        if (mq2CalibCount >= MQ2_CALIB_SAMPLES) {
            mq2Baseline   = mq2CalibTail / MQ2_CALIB_TAIL;
            mq2Calibrated = true;
            Serial.printf("[MQ2] 清新基线校准完成 = %d，报警方式：原始值-基线 > %d\n",
                          mq2Baseline, SMOKE_RISE_THRESHOLD);
        } else {
            Serial.printf("[MQ2] 校准中 %d/%d 原始=%d（30秒内勿喷酒精）\n",
                          mq2CalibCount, MQ2_CALIB_SAMPLES, raw);
        }
        return (uint16_t)raw;   // 校准期间也上报原始值
    }

    int rise = raw - mq2Baseline;
    if (rise < 0) rise = 0;
    Serial.printf("[MQ2] 原始=%d 基线=%d 增量=%d\n", raw, mq2Baseline, rise);
    return (uint16_t)raw;       // 上报原始值，报警在 checkAlarm 里按增量判断
}

/* ==================== 执行器控制 ==================== */
void applyCtrl(uint8_t mask) {
#if RELAY_ACTIVE_LOW
    digitalWrite(PIN_RELAY,  (mask & 0x01) ? LOW : HIGH);   // 低电平触发：LOW转、HIGH停
#else
    digitalWrite(PIN_RELAY,  (mask & 0x01) ? HIGH : LOW);   // 高电平触发：HIGH转、LOW停
#endif
    digitalWrite(PIN_LED,    (mask & 0x02) ? HIGH : LOW);
#if BUZZER_ACTIVE_HIGH
    digitalWrite(PIN_BUZZER, (mask & 0x04) ? HIGH : LOW);   // 高电平触发：HIGH响、LOW停
#else
    digitalWrite(PIN_BUZZER, (mask & 0x04) ? LOW : HIGH);   // 低电平触发：LOW响、HIGH停
#endif
    Serial.printf("[控制] 执行 mask=0x%02x  风扇:%s 灯光:%s 蜂鸣器:%s\n",
                  mask,
                  (mask & 0x01) ? "开" : "关",
                  (mask & 0x02) ? "开" : "关",
                  (mask & 0x04) ? "开" : "关");
}

/* ==================== 报警判定（带滞回） ==================== */
// 烟雾用"原始值 - 清新基线"的增量判断，自适应基线漂移；温度用绝对值。
// 已报警时用更宽松的恢复阈值，避免数值在阈值附近抖动导致执行器反复开关。
static bool checkAlarm(float temp, uint16_t smoke) {
    int t10 = (int)(temp * 10);
    int rise = (int)smoke - mq2Baseline;   // 相对清新基线的增量
    if (rise < 0) rise = 0;

    if (g_alarmState) {
        return (t10 > TEMP_THRESHOLD_X10 - TEMP_HYST_X10) ||
               (rise > SMOKE_RISE_THRESHOLD - SMOKE_RISE_HYST);  // 增量 ≤30 才解除
    }
    return (t10 > TEMP_THRESHOLD_X10) || (rise > SMOKE_RISE_THRESHOLD);  // 增量 >60 报警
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

/* ==================== 处理 TCP 完整帧 ==================== */
void handleFrame(uint8_t type, const uint8_t *payload, uint16_t plen) {
    if (type == MSG_REGISTER_ACK) {
        Serial.println("[注册] 网关已确认注册");
    } else if (type == MSG_CTRL) {
        if (plen >= sizeof(CtrlPayload)) {
            CtrlPayload cp;
            memcpy(&cp, payload, sizeof(CtrlPayload));

            // ★ 手动指令只记录期望状态；报警期间不立即执行（安全优先），解除后自动恢复
            g_manualMask = cp.ctrl_mask;
            if (!g_alarmState) {
                applyCtrl(g_manualMask);
            } else {
                Serial.printf("[控制] 报警中，手动 mask=0x%02x 已记录，报警解除后生效\n",
                              g_manualMask);
            }

            uint8_t out[HDR_SIZE + sizeof(CtrlPayload)];
            int m = proto_pack(out, MSG_CTRL_ACK, &cp, sizeof(CtrlPayload));
            tcp.write(out, m);
        }
    }
}

void processRx() {
    while (rxLen >= HDR_SIZE) {
        ProtoHeader *h = (ProtoHeader *)rxBuf;
        if (h->magic != PROTO_MAGIC) {
            memmove(rxBuf, rxBuf + 1, rxLen - 1);
            rxLen--;
            continue;
        }
        size_t frameLen = HDR_SIZE + h->length;
        if (rxLen < frameLen) break;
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
        Serial.println("\n[WiFi] 连接失败！请检查 SSID/密码，或重启后重试");
        delay(2000);
        ESP.restart();
    }
}

/* ==================== 连接网关 TCP ==================== */
bool connectGateway() {
    tcp.setTimeout(3000);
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

    // ★ 带滞回的报警判定
    bool alarmNow = checkAlarm(lastTemp, lastSmoke);
    uint8_t alarm = alarmNow ? 1 : 0;

    // ★ 报警状态变化时切换输出：报警→强制全开；恢复→回到手动期望状态
    //   仅在变化瞬间动作一次，避免每 2 秒重复刷屏/抖动
    if (!g_outputInit || alarmNow != g_alarmState) {
        g_alarmState = alarmNow;
        g_outputInit = true;
        uint8_t target = alarmNow ? ALARM_MASK : g_manualMask;
        applyCtrl(target);
        Serial.println(alarmNow ? "[联动] 超标！蜂鸣器+灯+风扇已强制开启"
                                : "[联动] 恢复正常，执行器已回到手动设定状态");
    }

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
    applyCtrl(0x00);   // 三个执行器全部关闭（继电器/蜂鸣器电平由各自的 ACTIVE 宏决定）

    Serial.println("============================================================");
    Serial.printf(" 智慧寝室 NodeMCU 节点启动: ID=%s\n", DEV_ID);
    Serial.println("============================================================");
    Serial.printf("[MQ2] 上电预热90秒后自学习基线；报警按相对增量 > %d\n",
                  SMOKE_RISE_THRESHOLD);

    connectWiFi();

    if (!gwIP.fromString(GATEWAY_IP)) {
        Serial.println("[错误] 网关 IP 格式不对，请检查 GATEWAY_IP");
    }

    udp.begin(UDP_DISCOVER_PORT);
    Serial.printf("[UDP] 监听 %d 等待网关广播\n", UDP_DISCOVER_PORT);
}

/* ==================== loop ==================== */
void loop() {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("[WiFi] 掉线，正在重连...");
        WiFi.reconnect();
        delay(1000);
        return;
    }

    handleUdpDiscovery();

    if (!tcpConnected || !tcp.connected()) {
        tcp.setTimeout(3000);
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

    while (tcp.available() > 0 && rxLen < sizeof(rxBuf)) {
        rxBuf[rxLen++] = (uint8_t)tcp.read();
    }
    processRx();

    unsigned long now = millis();

    if (now - lastReportMs >= 2000) {
        lastReportMs = now;
        reportData();
        tick++;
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
