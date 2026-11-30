/*
 * ESP32 + DS18B20 检测节点；Arduino-ESP32 3.x。
 * 依赖：OneWire、DallasTemperature（使用其异步转换接口）。
 * 三线供电：VCC -> 3.3V，GND -> GND，DATA -> GPIO15，4.7kΩ 上拉。
 * 不支持仅靠数据线的寄生供电。总线事务仍有毫秒级耗时，但不等待转换/WiFi。
 * ESP-NOW 与控制端必须同信道；重连扫描期间可能丢包，由 bootId/seq 检测。
 */
#include <Arduino.h>
#include <esp_now.h>
#include <WiFi.h>
#include <WebServer.h>
#include "network_portal.h"
#include <esp_wifi.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define ONE_WIRE_BUS 15
WebServer server(80);
NetworkPortal networkPortal(server, "TempSensor");
const uint8_t fallbackApChannel = 1;
constexpr uint32_t SAMPLE_PERIOD_MS = 5000;
constexpr uint32_t CONVERSION_MS = 750;  // DS18B20 最高 12 位分辨率的最长转换时间
constexpr uint32_t DISCOVERY_PERIOD_MS = 30000;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 10000;
constexpr uint32_t WIFI_RETRY_MS = 30000; // 退回备用信道后保留 30 秒通信窗口
constexpr uint32_t WIFI_STOP_POLL_MS = 100;
constexpr uint32_t WIFI_STOP_TIMEOUT_MS = 5000;
constexpr uint32_t STATS_PERIOD_MS = 60000;
constexpr uint32_t ESPNOW_RETRY_MS = 30000; // 失败后限频恢复，不阻塞采样/配网

OneWire oneWire(ONE_WIRE_BUS);
DallasTemperature sensors(&oneWire);
uint8_t broadcastAddr[] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// 控制端必须采用完全相同的字段/宽度/顺序；ESP32 小端线格式。
#pragma pack(push, 1)
struct TempData {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t bootId;
    uint32_t seq;
    uint64_t uptimeMs;
    float temp;
    uint8_t valid;
    uint8_t error; // 0正常，1无探头，2断线/CRC失败，3非法/越界，4现场策略拒绝85°C
    uint16_t reserved;
};
#pragma pack(pop)
static_assert(sizeof(TempData) == 32, "TempData wire size must be 32 bytes");
static_assert(offsetof(TempData, uptimeMs) == 16 && offsetof(TempData, temp) == 24 &&
              offsetof(TempData, reserved) == 30, "TempData wire offsets changed");

uint32_t bootId = 0;
uint32_t seqCounter = 0;
DeviceAddress probeAddress = {};
bool haveProbe = false;
bool discoveryAttempted = false;
uint32_t lastDiscoveryMs = 0;
uint32_t sampleTickMs = 0;
uint32_t conversionStartedMs = 0;
bool measurementPending = false;
uint8_t measurementError = 1;

enum class WifiState : uint8_t { CONNECTING, CONNECTED, STOPPING, FALLBACK };
WifiState wifiState = WifiState::STOPPING;
uint32_t wifiStateSinceMs = 0;
uint32_t lastWifiStopPollMs = 0;
esp_err_t lastWifiError = ESP_OK;
// 停止阶段三步各自的返回码；只在 STOPPING 轮询里更新，供超时日志精确定位。
esp_err_t lastStopErrDisconnect = ESP_OK, lastStopErrScan = ESP_OK, lastStopErrChannel = ESP_OK;
uint32_t wifiStopTimeoutTotal = 0;

uint32_t sendAttempts = 0;
uint32_t sendAccepted = 0;
uint32_t sendRejected = 0;
uint32_t invalidMeasurements = 0;
esp_err_t lastSendError = ESP_OK;
uint32_t lastStatsMs = 0;
bool espNowInitialized = false, espNowReady = false, espNowAttempted = false;
uint32_t lastEspNowAttemptMs = 0;

bool elapsed(uint32_t now, uint32_t since, uint32_t interval) {
    return static_cast<uint32_t>(now - since) >= interval;
}

void maintainESPNow(uint32_t now) {
    if (espNowReady || (espNowAttempted && !elapsed(now, lastEspNowAttemptMs, ESPNOW_RETRY_MS))) return;
    espNowAttempted = true; lastEspNowAttemptMs = now;
    if (!espNowInitialized) {
        const esp_err_t result = esp_now_init();
        if (result != ESP_OK) {
            lastSendError = result;
            Serial.printf("ESP-NOW初始化失败=%d，30秒后重试\n", (int)result);
            return;
        }
        espNowInitialized = true;
    }
    if (!esp_now_is_peer_exist(broadcastAddr)) {
        esp_now_peer_info_t peer = {};
        memcpy(peer.peer_addr, broadcastAddr, sizeof(broadcastAddr));
        peer.channel = 0; // 始终使用STA当前信道
        peer.ifidx = WIFI_IF_STA;
        peer.encrypt = false;
        const esp_err_t result = esp_now_add_peer(&peer);
        if (result != ESP_OK && result != ESP_ERR_ESPNOW_EXIST) {
            if (result == ESP_ERR_ESPNOW_NOT_INIT) espNowInitialized = false;
            lastSendError = result;
            Serial.printf("ESP-NOW广播节点恢复失败=%d，30秒后重试\n", (int)result);
            return;
        }
    }
    espNowReady = true;
    Serial.println("ESP-NOW已就绪，继续发送测温广播");
}

void discoverProbe(uint32_t now) {
    if (haveProbe || (discoveryAttempted &&
        !elapsed(now, lastDiscoveryMs, DISCOVERY_PERIOD_MS))) return;
    discoveryAttempted = true;
    lastDiscoveryMs = now;
    oneWire.reset_search();
    DeviceAddress candidate;
    // 本节点为单探头接线，限制搜索次数，防止异常多设备总线长时间占用 loop。
    // 直接发现 ROM，避免部分 DallasTemperature.begin() 版本的多轮延时重试。
    for (uint8_t i = 0; i < 8 && oneWire.search(candidate); ++i) {
        if (candidate[0] == 0x28 && OneWire::crc8(candidate, 7) == candidate[7]) {
            memcpy(probeAddress, candidate, sizeof(probeAddress));
            haveProbe = true;
            break;
        }
    }
}

void startMeasurement(uint32_t now) {
    ++seqCounter; // 每个实际测量尝试都占一个序号，包括无探头和转换失败；允许 uint32 回绕
    discoverProbe(now);
    measurementError = haveProbe ? 0 : 1;
    if (haveProbe) {
        if (!sensors.isConnected(probeAddress)) {
            haveProbe = false;
            measurementError = 2;
        } else {
            // 三线供电，按地址读取；广播启动转换不依赖库缓存的设备数量/分辨率。
            sensors.requestTemperatures();
        }
    }
    // 必须从 request 返回后计时；发现/总线事务耗时不能算进 750ms。
    conversionStartedMs = millis();
    measurementPending = true; // 无探头也在同一周期阶段发送，避免报文节拍突变
}

void finishMeasurement() {
    float temp = NAN;
    if (measurementError == 0) {
        if (!sensors.isConversionComplete()) {
            measurementError = 3; // 等足 750ms 仍未完成，不能把旧值当新测量
        } else {
            temp = sensors.getTempC(probeAddress);
            if (temp == DEVICE_DISCONNECTED_C) {
                measurementError = 2;
                haveProbe = false;
            } else if (!isfinite(temp) || temp < -55.0f || temp > 125.0f) {
                measurementError = 3;
            }
            // 用户现场策略：85°C视为疑似上电值，持续出现也不当成有效工作温度。
            if (measurementError == 0 && fabsf(temp - 85.0f) < 0.01f) measurementError = 4;
        }
    }

    TempData data = {};
    data.magic = 0x544D5032;
    data.version = 2;
    data.size = sizeof(TempData);
    data.bootId = bootId;
    data.seq = seqCounter;
    data.uptimeMs = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    data.valid = measurementError == 0 ? 1 : 0;
    data.error = measurementError;
    data.temp = data.valid ? temp : NAN;
    data.reserved = 0;
    if (!data.valid) ++invalidMeasurements;

    // 无论测量/WiFi状态如何，每次测量仅调用一次；不重传，不等待发送回调。
    ++sendAttempts;
    const esp_err_t result = esp_now_send(broadcastAddr,
        reinterpret_cast<const uint8_t*>(&data), sizeof(data));
    if (result == ESP_OK) {
        ++sendAccepted;
    } else {
        ++sendRejected;
        lastSendError = result;
        // 无线栈失去初始化或广播peer时，交回限频恢复；不为丢包循环重传同一份测量。
        if (result == ESP_ERR_ESPNOW_NOT_INIT) { espNowInitialized = false; espNowReady = false; }
        else if (result == ESP_ERR_ESPNOW_NOT_FOUND) espNowReady = false;
    }
    measurementPending = false;
}

void maintainSampling(uint32_t now) {
    if (measurementPending) {
        if (elapsed(now, conversionStartedMs, CONVERSION_MS)) finishMeasurement();
        return;
    }
    const uint32_t lateMs = now - sampleTickMs;
    if (lateMs < SAMPLE_PERIOD_MS) return;
    // 保留固定 5 秒时间格，不把转换耗时叠加进周期。异常长停顿跳过过期时间格，
    // 不突发补采/重复发送旧值；seq 只标识实际测量，uptimeMs 可识别采样停顿。
    sampleTickMs += (lateMs / SAMPLE_PERIOD_MS) * SAMPLE_PERIOD_MS;
    startMeasurement(now);
}

void startWiFiAttempt(uint32_t now) {
    wifiStateSinceMs = now;
    wifiState = networkPortal.beginConnection() ? WifiState::CONNECTING : WifiState::FALLBACK;
    if (wifiState == WifiState::FALLBACK) networkPortal.startFallback(networkPortal.stationDisconnected() ? fallbackApChannel : (uint8_t)WiFi.channel());
}

void stopWiFiAttempt(uint32_t now) {
    wifiState = WifiState::STOPPING;
    wifiStateSinceMs = now;
    lastWifiStopPollMs = now;
    // 部分 3.x WiFi.disconnect() 在尚未关联时直接返回，不能取消连接扫描。
    // 使用底层接口，保留 STA 无线电和 ESP-NOW。
    lastWifiError = esp_wifi_disconnect();
}

void maintainWiFiChannel(uint32_t now) {
    networkPortal.tick();
    if (networkPortal.requested() && wifiState != WifiState::STOPPING) stopWiFiAttempt(now);
    if (wifiState == WifiState::STOPPING) {
        if (elapsed(now, wifiStateSinceMs, WIFI_STOP_TIMEOUT_MS)) {
            wifiStopTimeoutTotal++;
            networkPortal.abortChange("停止/切信道超时：取消本次网络尝试并保留已保存配置；驱动是否停止尚未确认，稍后重试");
            wifiState = WifiState::FALLBACK; wifiStateSinceMs = now;
            networkPortal.startFallback((uint8_t)WiFi.channel());
            Serial.printf("检测板WiFi退出STOPPING，第%lu次超时 | disconnect=%d scan_stop=%d set_channel=%d | last=%d sta=%d ch=%d\n", (unsigned long)wifiStopTimeoutTotal, (int)lastStopErrDisconnect, (int)lastStopErrScan, (int)lastStopErrChannel, (int)lastWifiError, (int)WiFi.status(), (int)WiFi.channel());
            return;
        }
        if (!elapsed(now, lastWifiStopPollMs, WIFI_STOP_POLL_MS)) return;
        lastWifiStopPollMs = now;
        // 首次配网时STA本来就没有关联、也没在扫描，3.x下 disconnect()/scan_stop() 会返回
        // ESP_FAIL(-1) 等非零值。这些只表示“没有可停的对象”，不是致命错误；若据此提前
        // return，每100ms都卡在同一步，5秒后必然超时并把换网请求作废（首次配网必现）。
        // 真正的前置条件是“已无关联”，一律以 stationDisconnected() 为准。
        const esp_err_t disconnected = esp_wifi_disconnect();
        const esp_err_t scanStopped = esp_wifi_scan_stop();
        lastStopErrDisconnect = disconnected;
        lastStopErrScan = scanStopped;
        lastWifiError = (disconnected != ESP_OK && disconnected != ESP_ERR_WIFI_NOT_CONNECT) ? disconnected : scanStopped;
        if (!networkPortal.stationDisconnected()) { lastWifiError = ESP_ERR_WIFI_STATE; return; }
        networkPortal.startFallback();
        lastStopErrChannel = esp_wifi_set_channel(fallbackApChannel, WIFI_SECOND_CHAN_NONE);
        lastWifiError = lastStopErrChannel;
        // 已在目标信道时 esp_wifi_set_channel() 可能返回 ESP_FAIL；信道没变就不算失败，
        // 以实际信道为准，否则会为了“切到当前信道”白白等到5秒超时。
        if (lastStopErrChannel != ESP_OK && WiFi.channel() != fallbackApChannel) return;
        wifiState = WifiState::FALLBACK;
        wifiStateSinceMs = now;
        if (networkPortal.requested()) { networkPortal.consumeRequest(); startWiFiAttempt(now); }
        return;
    }

    if (WiFi.status() == WL_CONNECTED) {
        if (networkPortal.needsTrialAttempt()) {
            if (elapsed(now, wifiStateSinceMs, WIFI_RETRY_MS)) stopWiFiAttempt(now);
            return;
        }
        wifiState = WifiState::CONNECTED;
        return;
    }
    if (wifiState == WifiState::CONNECTED) {
        stopWiFiAttempt(now);
    } else if (wifiState == WifiState::CONNECTING) {
        if (elapsed(now, wifiStateSinceMs, WIFI_CONNECT_TIMEOUT_MS)) stopWiFiAttempt(now);
    } else if (elapsed(now, wifiStateSinceMs, WIFI_RETRY_MS)) {
        startWiFiAttempt(now);
    }
}

void reportStats(uint32_t now) {
    if (!elapsed(now, lastStatsMs, STATS_PERIOD_MS)) return;
    lastStatsMs = now;
    // 累计 API 接受/拒绝次数，ESP_OK 仅代表入队，不代表控制端收到广播。
    Serial.printf("boot=%lu seq=%lu send=%lu accepted=%lu rejected=%lu invalid=%lu "
                  "lastSendError=%d wifiState=%u lastWifiError=%d channel=%d\n",
                  static_cast<unsigned long>(bootId), static_cast<unsigned long>(seqCounter),
                  static_cast<unsigned long>(sendAttempts), static_cast<unsigned long>(sendAccepted),
                  static_cast<unsigned long>(sendRejected), static_cast<unsigned long>(invalidMeasurements),
                  static_cast<int>(lastSendError), static_cast<unsigned>(wifiState),
                  static_cast<int>(lastWifiError), WiFi.channel());
}

// 检测节点也启用任务看门狗：总线/库若卡死，复位后重新开始采样，
// 控制端最多 60 秒会发现数据超时并进入看护。
void setupWatchdog() {
    esp_task_wdt_config_t config = {};
    config.timeout_ms = 30000;
    config.idle_core_mask = 0;
    config.trigger_panic = true;
    esp_err_t err = esp_task_wdt_init(&config);
    if (err == ESP_ERR_INVALID_STATE) err = esp_task_wdt_reconfigure(&config);
    if (err == ESP_OK) esp_task_wdt_add(NULL);
    else Serial.printf("检测节点看门狗配置失败: %d\n", (int)err);
}

void setup() {
    Serial.begin(115200);
    // HardwareSerial无发送超时设置；普通串口日志可能等待TX。
    setupWatchdog();
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false); // 管理常规重连；核心可能仍对首次断开额外重试一次
    WiFi.mode(WIFI_STA);
    networkPortal.begin();
    server.on("/", HTTP_GET, []() {
        if (!networkPortal.authorize()) return;
        server.sendHeader("Location", "/wifi"); server.send(303);
    });
    server.begin();
    do { bootId = esp_random(); } while (bootId == 0);

    maintainESPNow(millis());

    // 地址发现与读取不依赖 begin() 的设备缓存；外部供电不需要寄生供电探测。
    sensors.setWaitForConversion(false);
    const uint32_t now = millis();
    lastStatsMs = now;
    sampleTickMs = now;
    startMeasurement(now); // 第一份报告在转换完成后，其后约每 5000ms 一份
    startWiFiAttempt(millis());
}

void loop() {
    esp_task_wdt_reset();
    maintainESPNow(millis());
    maintainSampling(millis());
    maintainWiFiChannel(millis());
    server.handleClient();
    reportStats(millis());
    delay(5);
}
