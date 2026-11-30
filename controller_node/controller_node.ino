/*
 * 温控系统 v3 控制节点，Arduino-ESP32 3.x；检测节点必须同时升级32字节V2协议。
 * GPIO13=风扇、GPIO14=水帘，低电平触发；通过 /wifi 设置网络；网页80端口。
 * 手机/电脑浏览器直接访问本控制板80端口，不需要电脑服务、数据库或互联网。
 * 不上传、不积累温度历史；控制在独立本机任务中执行。
 * ESP-NOW丢包/超时可见，失联看护与本地网页独立于外部服务器。
 * 按实际继电器核实供电/极性并共地，不要将GPIO接入5V。
 * 首次测试断开风扇/水泵市电负载；软件不能代替硬件过流/过热/急停保护。
 * 保留现有NVS温控参数，不挂载、不删除旧历史Flash。
 */

#include <esp_now.h>
// esp_wifi_set_channel() 在 esp_wifi.h 里声明。Arduino ESP32 core 3.x 的 WiFi.h
// 只带进 esp_wifi_types.h，不再带进 esp_wifi.h，漏了这一行会报
// "'esp_wifi_set_channel' was not declared in this scope"。
#include <esp_wifi.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include "network_portal.h"
#include "device_control.h"
#include <time.h>
#include <sys/time.h>
#include <esp_timer.h>
#include <esp_system.h>
#include <esp_random.h>
#include <stdlib.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stddef.h>

// ===== 引脚定义与继电器触发极性 =====
// 排风扇继电器、水帘继电器。特意选了 D13/D14：两者在经典 ESP32 上都是普通 GPIO，
// 不是 strapping 引脚，但 GPIO13/14 兼有 JTAG 功能；复位期间电平须实测，外接默认断开的驱动。不要改用 D12 —— 它是 MTDI，被拉高会把 VDD_SDIO 切到 1.8V，
// flash 欠压导致板子起不来，而低电平触发模块恰好会把它拉高。详见文件头说明。
#define RELAY_FAN 13
#define RELAY_WATER 14

// 触发极性：0 = 高电平触发（IN 给高电平继电器吸合）
//           1 = 低电平触发（IN 给低电平继电器吸合，模块跳线要设成 L）
// 当前接线按低电平触发；仅使用明确兼容3.3V逻辑的模块/隔离驱动。
// 继电器供电可以是5V，但GPIO端不得被上拉到5V，复位时需有外部默认关闭电平。
// 极性与模块不一致会导致输出相反，首次必须断开负载验证。
#define RELAY_ACTIVE_LOW 1

// ===== 配置参数（温控参数存NVS；手动档位只在当前上电会话有效）=====
float targetTempMin = 30.0;    // 目标温度下限(°C)
float targetTempMax = 35.0;    // 目标温度上限(°C)
int waterDurationMin = 2;      // 水帘单次润湿时长(分钟)
int waterDryIntervalMin = 20;  // 水帘关闭后再次补湿间隔(分钟)
int minRunTimeMin = 5;         // 排风扇最小运行时间(分钟)
int fanManual = 0;            // 0=自动,1=强制开,2=强制关
int waterManual = 0;          // 0=自动,1=强制开,2=强制关
int watchdogMode = 1;         // 失联看护：0=仅手动,1=自动通风降温(默认,降温场景)
// fanMode 排风扇运行风格：
//   0 = 按需启停（默认）：温度 ≥ 上限开、≤ 下限停。适用于"上下限就是正常运行区间"的场景
//       —— 例如机房常年 30~35°C 属于正常，只有超出才需要降温，区间内设备不动作。
//   1 = 连续运行：温度 ≥ 上限开，之后一直运行到"下限 − 迟滞"才停，且一次至少连开 fanHoldTimeMin 分钟。
//       适用于房间本身是持续热源、希望一旦启动就长时间通风的场景。注意它要求温度降到下限以下才停，
//       所以当"下限"就是正常温度时，用这个模式会导致风扇长时间不停。
int fanMode = 0;
int fanHoldTimeMin = 30;      // 连续运行模式下的最短连续运行时间(分钟)
int fanReleaseMargin = 2;     // 连续运行模式下，温度需比下限再低这么多度才允许停（防擦边抖动）
int fanMaxHoldMin = 120;      // 定时休息：连续运行多少分钟后停机
bool fanRestEnabled = false; // 新硬休息规则默认关闭，需用户明确启用
int fanRestMinutes = 10;     // 每轮强制休息分钟数

// ===== 水帘日程（总开关 + 启用日期范围）=====
// 场景：机房/温室可能只在某段时间需要水帘降温（例如只在夏季），
// 或者需要长期彻底停用（检修、不需要加湿的时段）。
// 注意：手动强制开启也要受总开关和日期范围约束——否则"设了禁用却还在喷水"会让人措手不及。
bool waterCurtainEnabled = true;  // 总开关：关掉后水帘彻底不工作，自动和手动都不行
String waterEnableFrom = "";      // 启用起始日期 "YYYY-MM-DD"，留空表示不限
String waterEnableTo = "";        // 启用结束日期 "YYYY-MM-DD"，留空表示不限

// ===== WiFi 配置 =====
// 网络凭据通过 /wifi 设置并写入独立NVS，不在源码中硬编码。

// ===== 超时保护 =====
// 60 秒而不是 30 秒：检测节点每 30 秒会断开重连一次 WiFi，扫描最长 10 秒；
// 控制器自己也每 30 秒 WiFi.begin 一次，扫描最长 15 秒。两边窗口叠加时，
// 30 秒阈值会在"其实还活着"的链路上来回进入/退出看护，把风扇和水帘反复拉起。
const unsigned long tempTimeout = 60000;
// 上电宽限期：首包通常 5 秒内到达，但断电恢复/远程重启时不能因为"还没收到过数据"
// 就直接按失联处理。宽限期内保持继电器断开，既不进看护，也不自动开风扇。
const unsigned long startupGraceMs = 60000;
const unsigned long invalidGraceMs = 30000; // 明确无效读数：自最后有效样本起30秒后才启动看护
const unsigned long manualLeaseMs = 1800000; // 手动档位仅本次上电有效，30分钟自动释放
// 选定的检测节点长时间没有任何包时，允许重新选择身份（换板/换探头后不必整机重启）。
// 只有原节点彻底沉默才会换，避免旁边设备抢一包就顶掉正在工作的节点。
const unsigned long sensorReselectMs = 600000;
// 日程使用的可信时间戳下限：2020-09-13。未设置日期范围时不依赖NTP。
const time_t MIN_TRUSTED_TIMESTAMP = 1600000000;
const uint8_t fallbackApChannel = 1;
const unsigned long fanMinOffTime = 120000; // 排风扇最短停机间隔 2 分钟（防抖靠启停阈值迟滞，不靠拉长这个值）
const unsigned long wifiCheckInterval = 30000;

// ===== 失联看护（默认按“降温”用途：失联时自动通风）=====
// watchdogMode: 0=失联时仅保留手动控制(不自动通风) 1=失联时自动开排风扇通风降温(默认)
// 注意：默认值按“降温”场景确定。若日后改为防冻（低温）用途，必须改为 0 并重新评估策略。
const unsigned long watchdogWaterTimeout = 1800000; // 所有模式水帘连续运行硬上限30分钟
const float overheatBypassDelta = 3.0;              // 越过有效上限这么多度即忽略最短停机

// 风扇定时休息是独立总规则：开启后覆盖自动、手动、失联看护及过温旁路。
// 关闭只取消定时休息，不改变正常温控启停/手动关闭/最短停机保护。

// ===== 全局对象 =====
WebServer server(80);
NetworkPortal networkPortal(server, "TempController");
Preferences prefs;
// HTTP解析/发送只在Arduino loop任务运行；控制任务不调用WebServer。
// 短锁只保护状态快照和配置应用，绝不在持锁时读写客户端套接字。
SemaphoreHandle_t stateMutex = nullptr;
bool controlTaskReady = false;
class StateGuard {
    bool held_ = false;
public:
    StateGuard() { lock(); }
    void lock() { if (!held_ && stateMutex) held_ = xSemaphoreTake(stateMutex, portMAX_DELAY) == pdTRUE; }
    void unlock() { if (held_) { held_ = false; xSemaphoreGive(stateMutex); } }
    ~StateGuard() { unlock(); }
    StateGuard(const StateGuard&) = delete;
    StateGuard& operator=(const StateGuard&) = delete;
};
struct __attribute__((packed)) LegacyConfigRecordV1 {
    uint32_t version;
    float low, high;
    int32_t waterDur, waterDry, minRun, wdtMode, fanMode, fanHold, fanRelM, fanMaxH;
    uint8_t enabled;
    char from[11], to[11];
    uint32_t checksum;
};
static_assert(sizeof(LegacyConfigRecordV1) == 71, "control NVS layout changed");

struct __attribute__((packed)) ConfigRecord {
    uint32_t version;
    float low, high;
    int32_t waterDur, waterDry, minRun, wdtMode, fanMode, fanHold, fanRelM, fanMaxH;
    uint8_t enabled;
    char from[11], to[11];
    uint8_t restEnabled;
    int32_t restMinutes;
    uint32_t checksum;
};
static_assert(sizeof(ConfigRecord) == 76, "control NVS layout changed");

// ===== 状态变量 =====
bool fanOn = false, waterOn = false;
unsigned long fanStartTime = 0, waterStartTime = 0;
unsigned long fanLastStopTime = 0;
unsigned long fanRestStopTime = fanMinOffTime;
bool fanResting = false;
unsigned long fanRestStartedAt = 0;
unsigned long fanLastRunMs = 0;
bool fanHasStopped = false;
unsigned long waterLastStopTime = 0;
bool waterHasRun = false;
float currentTemp = 0.0;
unsigned long lastTempReceived = 0;
bool tempReceived = false, dataTimeout = true;
bool watchdogActive = false;                  // 本次失联是否已进入看护逻辑
unsigned long watchdogCycleStart = 0;         // 本次失联看护的起始时刻（用于网页显示看护总时长）
bool watchdogWaterForceClosed = false;        // 水帘已被看护逻辑强制关闭，等待用户重新设置
unsigned long lastWiFiCheck = 0;              // WiFi 重连检查节流（maintainWiFi 使用）
bool wifiRouterOk = false;                    // 路由器当前是否连着（用于只在状态变化时打一行日志）
uint32_t configRevision = 1; // 只在持久化参数提交成功后增长
uint32_t stateRevision = 1;  // 手动档位/到期/解锁等运行状态另计
uint32_t controlStackMinBytes = 0;
unsigned long lastStackCheckAt = 0;
bool rebootRequested = false;
unsigned long rebootRequestedAt = 0;
unsigned long lastDebugPrintAt = 0;
unsigned long fanManualAt = 0, waterManualAt = 0;
bool configStorageError = false, waterLockStorageError = false, waterLockDirty = false;
bool waterUnlockHold = false; // 独立解锁后保持关闭，直到明确选择水帘档位
unsigned long lastLockPersistAt = 0;
bool waterAutoPaused = false;
unsigned long waterPausedAt = 0;
unsigned long waterAutoAccumulatedMs = 0;

// ===== 有效阈值 =====
// 已移除季节模式与动态阈值调节：这里始终等于用户设定的目标上下限，不再有任何自动偏移。
float effectiveHigh = 35.0;
float effectiveLow = 30.0;

// ===== 前置声明 =====
// Arduino IDE 会自动生成函数原型，但 PlatformIO / 纯 C++ 编译不会。
// 这里显式声明所有"先使用、后定义"的入口，避免换构建系统后报未声明。
bool saveConfig();
ConfigRecord captureConfig();
void applyConfig(const ConfigRecord& record);
bool persistWaterLock();
void handleWaterUnlock();
String buildStatusJson();
void controlTask(void*);
void sanitizeConfig();
void handleRoot();
void handleStatus();
void handleConfig();
String getConfigPage();
void enterWatchdog(unsigned long now);
void exitWatchdog(unsigned long now);
void updateControlWatchdog(unsigned long now);
void updateControl();
void controlRelays();
void runLocalControl();
void startFan(unsigned long now);
void stopFan(unsigned long now);
void startWater(unsigned long now);
void stopWater(unsigned long now);
void pauseAutoWater(unsigned long now);
unsigned long waterCycleRunMs(unsigned long now);
void updateFanRest(unsigned long now);
bool networkChangeHolding(unsigned long now);

// ===== ESP-NOW 数据结构 =====
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t bootId;
    uint32_t seq;
    uint64_t uptimeMs;
    float temp;
    uint8_t valid;
    uint8_t error;
    uint16_t reserved;
} TempData;
static_assert(sizeof(TempData) == 32, "sensor wire protocol must be 32 bytes");
struct ReceivedSample {
    TempData data;
    uint64_t receivedMs;
    uint8_t mac[6];
};
QueueHandle_t sensorRxQueue = nullptr;
volatile uint32_t sensorRxDropped = 0;
uint32_t sensorMissingTotal = 0, sensorDuplicateTotal = 0;
uint32_t sensorBootId = 0, lastSensorSequence = 0;
uint64_t sensorReceivedMs = 0;
uint8_t sensorError = 1;
bool sensorValid = false, sensorIdentityKnown = false;
uint8_t selectedSensorMac[6] = {};
// 本机换网的有界保护；状态由短锁保护，不跨板通知、不伪造测温时间戳。
bool networkChangeHoldStarted = false;
unsigned long networkChangeHoldAt = 0;
const unsigned long networkChangeHoldMs = 90000;
bool networkChangeHolding(unsigned long now) {
    return networkChangeHoldStarted && (unsigned long)(now - networkChangeHoldAt) < networkChangeHoldMs;
}
void beginNetworkChangeHold(uint32_t now) {
    StateGuard guard;
    networkChangeHoldStarted = true; networkChangeHoldAt = now;
    if (waterManual == 0) pauseAutoWater(now);
    controlRelays(); // 仅新接受的事务调用；被409拒绝的重复请求和页面刷新不会延期。
}

// ==================== ESP-NOW 接收回调 ====================

void onReceive(const esp_now_recv_info *info, const uint8_t *data, int len) {
    if (data == nullptr || len != (int)sizeof(TempData)) return;
    TempData td;
    memcpy(&td, data, sizeof(td));
    if (td.magic != 0x544D5032 || td.version != 2 || td.size != sizeof(TempData)) return;
    // ESP-IDF 5.5的src_addr是uint8_t*而非内嵌数组，须保留判空。
    if (!sensorRxQueue || !info || !info->src_addr) return;
    ReceivedSample sample;
    sample.data = td;
    sample.receivedMs = (uint64_t)esp_timer_get_time() / 1000ULL;
    memcpy(sample.mac, info->src_addr, 6);
    // WiFi 回调只搬运数据；温控状态只在持有状态锁时访问。
    if (xQueueSend(sensorRxQueue, &sample, 0) != pdTRUE) sensorRxDropped++;
}

bool validFloat(float value) {
    return !isnan(value) && !isinf(value);
}

// 仅指定日期的水帘日程依赖可信日历；温控/网页不依赖互联网。
bool clockSynced() {
    return time(nullptr) >= MIN_TRUSTED_TIMESTAMP;
}

void startFan(unsigned long now) {
    if (fanResting) return; // 任何启动入口都不能绕过硬休息
    if (!fanOn) {
        fanOn = true;
        fanStartTime = now;
    }
}

void stopFan(unsigned long now) {
    if (fanOn) {
        fanLastRunMs = now - fanStartTime;
        fanOn = false;
        fanLastStopTime = now;
        fanHasStopped = true;
        fanRestStopTime = fanMinOffTime; // 手动停机也必须启动停机保护
    }
}

// ==================== 排风扇状态机（唯一的启停入口）====================
// 设计目标：排风扇绝不能出现“开 1 分钟就停、停一下又开”的短周期循环。
// 三条硬约束在这里强制执行，任何调用方都无法绕过：
//   1. 最短连续运行：启动后必须运行满 minRunMin 分钟才允许停机
//      （重启关机、开启的定时休息上限除外）
//   2. 最短停机间隔：停机后必须等待一段时间才允许再启动
//      （唯一例外是失控旁路：温度超出上限 overheatBypassDelta 度时立即启动，
//        它绕过的是"停机间隔"这个启动条件，不影响上面的停机保护；
//        "手动强制关闭"也受同一过温旁路约束，不能把过热中的风扇锁死）
//   3. 启停用不同阈值：连续运行模式（机房）温度要跌破“下限 - 迟滞”才停，回升到上限才开，
//      迟滞区间足够宽，从根上消除阈值附近来回抖动
// 定时硬休息与关机安全覆盖可直接stopFan；其余路径使用此状态机。

void controlFan(bool autoWantOn, bool overheat, bool forceOn, bool forceOff,
                bool faultMode, unsigned long faultRestMs, unsigned long minRunMin) {
    unsigned long now = millis();
    unsigned long runMs = fanOn ? now - fanStartTime : 0;
    bool minRunOk = !fanOn || runMs >= minRunMin * 60000UL;
    unsigned long sinceStop = now - fanLastStopTime;
    bool restOk = !fanHasStopped || sinceStop >= fanRestStopTime;
    if (fanResting) { stopFan(now); return; } // 优先于过温及手动强制开

    // ① 手动强制关闭 / 手动强制开启：明确的用户意图，但仍受最短运行与停机间隔保护
    if (forceOff) {
        if (!overheat) {
            if (fanOn) {
                if (!minRunOk) {
                    static unsigned long lastNotice = 0;
                    if (now - lastNotice >= 30000) {
                        lastNotice = now;
                        Serial.println(">> 手动停机等待最短运行时间结束");
                    }
                    return;
                }
                stopFan(now);
                Serial.println(">> 手动关闭排风扇");
            }
            return;
        }
        // 过温旁路：强制关闭只是用户的常规意图，不能把已经过热的风扇锁死。
        // 不 return，继续按自动/过热逻辑运行；温度回落后 forceOff 会重新生效。
        static unsigned long lastBypassNotice = 0;
        if (now - lastBypassNotice >= 60000) {
            lastBypassNotice = now;
            Serial.printf(">> 温度%.1f°C 已超出有效上限%.1f°C 达%.1f°C: 忽略手动强制关闭，允许排风扇过热运行\n",
                currentTemp, effectiveHigh, currentTemp - effectiveHigh);
        }
    }
    if (forceOn) {
        if (!fanOn) {
            if (!restOk && !overheat) {
                static unsigned long lastNotice = 0;
                if (now - lastNotice >= 30000) {
                    lastNotice = now;
                    Serial.println(">> 手动启动等待停机保护时间结束");
                }
                return;
            }
            startFan(now);
            Serial.println(">> 手动开启排风扇");
        }
        return;
    }

    // ② 数据长时间不可用：停机冷却（看护逻辑会安排下一轮），并把停机间隔置满
    // 同样要等最短运行时间跑满 —— 否则"任何路径都无法绕过最短连续运行"这句话就不成立
    if (faultMode) {
        if (fanOn) {
            if (!minRunOk) {
                static unsigned long lastHoldMsg2 = 0;
                if (now - lastHoldMsg2 > 30000) {
                    lastHoldMsg2 = now;
                    Serial.printf(">> 看护停机被暂缓: 排风扇仅运行%lu/%lu分钟，需跑满后再停\n",
                        runMs / 60000UL, minRunMin);
                }
                return;
            }
            stopFan(now);
            fanRestStopTime = faultRestMs;
            Serial.printf(">> 失联看护: 排风扇已连续运行%lu分钟，停机冷却%lu分钟\n",
                runMs / 60000UL, faultRestMs / 60000UL);
        }
        return;
    }

    // ③ 自动控制：需要开
    if (autoWantOn) {
        if (fanOn) return;
        if (restOk || overheat) {
            startFan(now);
            if (overheat && !restOk) {
                Serial.printf(">> 温度%.1f°C 已超出有效上限%.1f°C 达%.1f°C: 忽略停机间隔立即开启排风扇\n",
                    currentTemp, effectiveHigh, currentTemp - effectiveHigh);
            } else if (overheat) {
                Serial.printf(">> 温度%.1f°C 已超出有效上限%.1f°C 达%.1f°C: 立即开启排风扇\n",
                    currentTemp, effectiveHigh, currentTemp - effectiveHigh);
            } else if (fanMode == 1) {
                Serial.printf(">> 温度%.1f°C ≥ 阈值%.1f°C: 开启排风扇，本模式下一次运行至少%lu分钟\n",
                    currentTemp, effectiveHigh, minRunMin);
            } else {
                Serial.printf(">> 温度%.1f°C ≥ 阈值%.1f°C: 开启排风扇\n", currentTemp, effectiveHigh);
            }
        }
        return;
    }

    // ④ 自动控制：需要停（必须在最短运行时间满足之后才允许）
    if (fanOn) {
        if (!minRunOk) {
            static unsigned long lastHoldMsg = 0;
            if (now - lastHoldMsg > 30000) {
                lastHoldMsg = now;
                Serial.printf(">> 温度%.1f°C 已低于下限，但排风扇仅运行%lu/%lu分钟: 保持运行\n",
                    currentTemp, runMs / 60000UL, minRunMin);
            }
            return;
        }
        fanRestStopTime = fanMinOffTime;   // 基础停机间隔；真正的防抖靠“启动/停机用不同阈值”的迟滞区间
        stopFan(now);
        Serial.printf(">> 温度%.1f°C ≤ 阈值%.1f°C + 运行%lu≥%lu分钟: 关闭排风扇，至少停机%lu分钟\n",
            currentTemp, effectiveLow, runMs / 60000UL, minRunMin, fanRestStopTime / 60000UL);
    }
}

unsigned long waterCycleRunMs(unsigned long now) {
    return waterAutoAccumulatedMs + (waterOn ? (unsigned long)(now - waterStartTime) : 0UL);
}

void startWater(unsigned long now) {
    if (!waterOn) {
        if (!waterAutoPaused) waterAutoAccumulatedMs = 0;
        waterAutoPaused = false;
        waterOn = true; waterStartTime = now; waterHasRun = true;
    }
}

void pauseAutoWater(unsigned long now) {
    if (waterOn && waterManual == 0) {
        waterAutoAccumulatedMs += now - waterStartTime;
        waterOn = false; waterAutoPaused = true; waterPausedAt = now;
        // 暂停不宣告周期结束，也不重新启动完整干燥间隔。
    }
}

void stopWater(unsigned long now) {
    if (waterOn || waterAutoPaused) {
        waterLastStopTime = waterOn ? now : waterPausedAt;
        waterOn = false; waterAutoPaused = false; waterAutoAccumulatedMs = 0;
    }
}

bool waterCanAutoStart(unsigned long now) {
    if (waterAutoPaused || !waterHasRun) return true;
    return (unsigned long)(now - waterLastStopTime) >= (unsigned long)waterDryIntervalMin * 60000UL;
}

void updateFanRest(unsigned long now) {
    if (!fanRestEnabled) {
        fanResting = false;
        return;
    }
    unsigned long restMs = (unsigned long)fanRestMinutes * 60000UL;
    if (fanResting) {
        if ((unsigned long)(now - fanRestStartedAt) < restMs) {
            stopFan(now);
            return;
        }
        fanResting = false;
        // 完整定时休息已满足保护；不在用户设定时长之外再叠加普通停机间隔。
        fanRestStopTime = 0;
        Serial.println(">> 风扇定时休息结束，恢复按当前档位/温度判断");
    }
    if (fanOn && (unsigned long)(now - fanStartTime) >= (unsigned long)fanMaxHoldMin * 60000UL) {
        stopFan(now); fanResting = true; fanRestStartedAt = now;
        fanRestStopTime = 0;
        stateRevision++;
        Serial.printf(">> 风扇连续运行达到%d分钟：硬休息%d分钟，高温/强制开/看护均不可绕过\n", fanMaxHoldMin, fanRestMinutes);
    }
}

// 把 "YYYY-MM-DD" 压成一个可比较的整数（20260930），格式不对或为空返回 0
long parseDateKey(const String& text) {
    if (text.length() != 10) return 0;
    if (text.charAt(4) != '-' || text.charAt(7) != '-') return 0;
    for (unsigned int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) continue;
        char ch = text.charAt(i);
        if (ch < '0' || ch > '9') return 0; // ASCII明确校验，无signed-char/ctype未定义行为
    }
    // 热路径不创建substring/String临时对象，不依赖需要失效管理的缓存。
    int year = (text[0]-'0')*1000 + (text[1]-'0')*100 + (text[2]-'0')*10 + text[3]-'0';
    int month = (text[5]-'0')*10 + text[6]-'0', day = (text[8]-'0')*10 + text[9]-'0';
    if (year < 1970 || year > 2199 || month < 1 || month > 12) return 0;
    const uint8_t days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int maxDay = days[month-1] + (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
    if (day < 1 || day > maxDay) return 0;
    return year * 10000L + month * 100L + day;
}

// 水帘当前是否允许工作。三重判断，任一不满足就禁用：
//   1. 总开关打开
//   2. 指定日期时设备时间必须已同步；不设日期则不依赖公网
//   3. 今天落在启用的日期范围内（两端留空表示不限）
bool waterCurtainAllowed() {
    if (!waterCurtainEnabled) return false;
    // 不限日期时，温控不依赖公网时间；指定日期时必须有可信日历。
    if (!waterEnableFrom.length() && !waterEnableTo.length()) return true;
    if (!clockSynced()) return false;
    long from = parseDateKey(waterEnableFrom), to = parseDateKey(waterEnableTo);
    if ((waterEnableFrom.length() && !from) || (waterEnableTo.length() && !to)) return false;

    time_t now = time(nullptr);
    struct tm timeinfo;
    if (localtime_r(&now, &timeinfo) == nullptr) return false;  // 取不到日期时保守禁用
    long today = (long)(timeinfo.tm_year + 1900) * 10000L +
                 (long)(timeinfo.tm_mon + 1) * 100L + (long)timeinfo.tm_mday;

    if (from != 0 && today < from) return false;
    if (to != 0 && today > to) return false;
    return true;
}

// 判断字符串是否是纯数字（可选符号、可选小数）。用于配置提交的严格校验。
// 必要性：String::toInt() 对 "undefined"/"abc" 一律返回 0，而 0 往往落在合法区间内，
// 于是表单里一个拼错或缺失的字段会**静默把参数改成 0** —— 这种错误极难排查。
bool isNumericArg(const String& text) {
    if (text.length() == 0) return false;
    int i = 0;
    if (text.charAt(0) == '-' || text.charAt(0) == '+') i = 1;
    if (i >= (int)text.length()) return false;
    bool digitSeen = false;
    bool dotSeen = false;
    for (; i < (int)text.length(); i++) {
        char c = text.charAt(i);
        if (c >= '0' && c <= '9') { digitSeen = true; continue; }
        if (c == '.' && !dotSeen) { dotSeen = true; continue; }
        return false;
    }
    return digitSeen;
}

void sanitizeConfig() {
    if (!validFloat(targetTempMin) || targetTempMin < -40.0 || targetTempMin > 80.0) {
        targetTempMin = 30.0;
    }
    if (!validFloat(targetTempMax) || targetTempMax < -40.0 || targetTempMax > 80.0) {
        targetTempMax = 35.0;
    }
    if (targetTempMin >= targetTempMax) {
        targetTempMin = 30.0;
        targetTempMax = 35.0;
    }
    effectiveLow = targetTempMin;
    effectiveHigh = targetTempMax;
    if (waterDurationMin < 1) waterDurationMin = 2;
    if (waterDurationMin > 30) waterDurationMin = 30; // 迁移旧配置，禁止超长自动喷水
    if (waterDryIntervalMin < 1 || waterDryIntervalMin > 1440) waterDryIntervalMin = 20;
    if (minRunTimeMin < 1 || minRunTimeMin > 1440) minRunTimeMin = 5;
    if (fanManual < 0 || fanManual > 2) fanManual = 0;
    if (waterManual < 0 || waterManual > 2) waterManual = 0;
    if (watchdogMode < 0 || watchdogMode > 1) watchdogMode = 1;
    if (fanMode < 0 || fanMode > 1) fanMode = 0;
    if (fanHoldTimeMin < 1 || fanHoldTimeMin > 1440) fanHoldTimeMin = 30;
    if (fanReleaseMargin < 0 || fanReleaseMargin > 20) fanReleaseMargin = 2;
    if (fanMaxHoldMin < 1 || fanMaxHoldMin > 1440) fanMaxHoldMin = 120;
    if (fanRestMinutes < 1 || fanRestMinutes > 1440) fanRestMinutes = 10;
    // 硬休息优先于最短运行，允许运行上限小于最短运行设置。

    // 非法旧配置按禁用处理，不能把“日期错误”悄悄放宽为“不限日期”。
    if (waterEnableFrom.length() > 0 && parseDateKey(waterEnableFrom) == 0) waterCurtainEnabled = false;
    if (waterEnableTo.length() > 0 && parseDateKey(waterEnableTo) == 0) waterCurtainEnabled = false;
    long fromKey = parseDateKey(waterEnableFrom);
    long toKey = parseDateKey(waterEnableTo);
    if (fromKey != 0 && toKey != 0 && fromKey > toKey) {
        waterCurtainEnabled = false;
    }
}

// ==================== 配置存储 ====================

void loadConfig() {
    bool legacyOpened = prefs.begin("config", false);
    if (!legacyOpened) Serial.println("旧配置未打开，使用默认值或新版配置");
    if (legacyOpened && !prefs.isKey("wtLock") && prefs.putBool("wtLock", false) != 1) legacyOpened = false;
    targetTempMin = prefs.getFloat("tMin", 30.0);
    targetTempMax = prefs.getFloat("tMax", 35.0);
    // 使用新参数名，避免沿用旧版“10分钟连续运行”的配置
    waterDurationMin = prefs.getInt("waterWet", 2);
    waterDryIntervalMin = prefs.getInt("waterDry", 20);
    minRunTimeMin = prefs.getInt("minRun", 5);
    fanManual = waterManual = 0; // 旧NVS手动档位不再跨重启恢复
    watchdogMode = prefs.getInt("wdtMode", 1);
    // 用新键名 fanModeV2：旧固件把 fanMode 默认写成了"连续运行"，而它存在 NVS 里会一直沿用。
    // 换成新键名后，已烧录过的设备也会采用新的默认值（按需启停），不需要手动改。
    fanMode = prefs.getInt("fanModeV2", 0);
    fanHoldTimeMin = prefs.getInt("fanHold", 30);
    fanReleaseMargin = prefs.getInt("fanRelM", 2);
    fanMaxHoldMin = prefs.getInt("fanMaxH", 120);
    waterCurtainEnabled = prefs.getBool("wtEnable", true);
    waterEnableFrom = prefs.getString("wtFrom", "");
    waterEnableTo = prefs.getString("wtTo", "");
    // 水帘跑到 30 分钟上限后的锁定必须跨重启保留；否则重启后 waterMan=1 会自动再喷。
    watchdogWaterForceClosed = prefs.getBool("wtLock", true);
    prefs.end();
    fanRestEnabled = false; fanRestMinutes = 10; // 升级不自动开启新增硬停规则
    // 新版整包配置优先；不逐键覆盖，避免断电时保存出半新半旧的组合。
    Preferences p;
    if (p.begin("control-v1", false)) {
        if (p.isKey("profile")) {
            ConfigRecord saved = {};
            bool ok = false;
            size_t size = p.getBytesLength("profile");
            if (size == sizeof(saved) && p.getBytes("profile", &saved, sizeof(saved)) == sizeof(saved)) {
                uint32_t hash = 2166136261UL;
                const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&saved);
                for (size_t i = 0; i < offsetof(ConfigRecord, checksum); ++i) hash = (hash ^ bytes[i]) * 16777619UL;
                ok = saved.version == 2 && saved.checksum == hash && saved.from[10] == 0 && saved.to[10] == 0 && saved.restEnabled <= 1;
            } else if (size == sizeof(LegacyConfigRecordV1)) {
                LegacyConfigRecordV1 legacy = {};
                if (p.getBytes("profile", &legacy, sizeof(legacy)) == sizeof(legacy)) {
                    uint32_t hash = 2166136261UL;
                    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&legacy);
                    for (size_t i = 0; i < offsetof(LegacyConfigRecordV1, checksum); ++i) hash = (hash ^ bytes[i]) * 16777619UL;
                    ok = legacy.version == 1 && legacy.checksum == hash && legacy.from[10] == 0 && legacy.to[10] == 0;
                    if (ok) {
                        memcpy(&saved, &legacy, offsetof(LegacyConfigRecordV1, checksum));
                        saved.version = 2; saved.restEnabled = 0; saved.restMinutes = 10;
                    }
                }
            }
            if (ok) applyConfig(saved);
            else { configStorageError = true; waterCurtainEnabled = false; }
        }
        p.end();
    } else { configStorageError = true; waterCurtainEnabled = false; }
    // 如果旧锁无法读取，不猜测其安全状态：保守锁水，待用户显式解锁。
    if (!legacyOpened) { watchdogWaterForceClosed = true; waterLockStorageError = true; }
    sanitizeConfig();
}

// 安全锁独立写入，并读回核验；失败时RAM仍保持锁定，每5秒重试，不刷Flash。
bool persistWaterLock() {
    Preferences p;
    bool ok = p.begin("config", false);
    if (ok) {
        ok = p.putBool("wtLock", watchdogWaterForceClosed) == 1;
        ok = ok && p.isKey("wtLock") && p.getBool("wtLock", !watchdogWaterForceClosed) == watchdogWaterForceClosed;
        p.end();
    }
    waterLockStorageError = !ok;
    waterLockDirty = !ok;
    lastLockPersistAt = millis();
    return ok;
}

ConfigRecord captureConfig() {
    ConfigRecord r;
    memset(&r, 0, sizeof(r)); // 包括padding，校验不依赖栈残留
    r.version = 2; r.low = targetTempMin; r.high = targetTempMax;
    r.waterDur = waterDurationMin; r.waterDry = waterDryIntervalMin; r.minRun = minRunTimeMin;
    r.wdtMode = watchdogMode; r.fanMode = fanMode; r.fanHold = fanHoldTimeMin;
    r.fanRelM = fanReleaseMargin; r.fanMaxH = fanMaxHoldMin; r.enabled = waterCurtainEnabled;
    r.restEnabled = fanRestEnabled; r.restMinutes = fanRestMinutes;
    waterEnableFrom.toCharArray(r.from, sizeof(r.from)); waterEnableTo.toCharArray(r.to, sizeof(r.to));
    uint32_t hash = 2166136261UL;
    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&r);
    for (size_t i = 0; i < offsetof(ConfigRecord, checksum); ++i) hash = (hash ^ bytes[i]) * 16777619UL;
    r.checksum = hash;
    return r;
}

void applyConfig(const ConfigRecord& r) {
    targetTempMin = r.low; targetTempMax = r.high;
    effectiveLow = r.low; effectiveHigh = r.high;
    waterDurationMin = r.waterDur; waterDryIntervalMin = r.waterDry; minRunTimeMin = r.minRun;
    watchdogMode = r.wdtMode; fanMode = r.fanMode; fanHoldTimeMin = r.fanHold;
    fanReleaseMargin = r.fanRelM; fanMaxHoldMin = r.fanMaxH; waterCurtainEnabled = r.enabled;
    waterEnableFrom = r.from; waterEnableTo = r.to;
    fanRestEnabled = r.restEnabled != 0; fanRestMinutes = r.restMinutes;
}

bool saveConfig() {
    ConfigRecord record = captureConfig(), verify = {};
    Preferences p;
    bool ok = p.begin("control-v1", false);
    if (ok) {
        ok = p.putBytes("profile", &record, sizeof(record)) == sizeof(record);
        ok = ok && p.getBytes("profile", &verify, sizeof(verify)) == sizeof(verify) &&
             memcmp(&record, &verify, sizeof(record)) == 0;
        p.end();
    }
    configStorageError = !ok;
    return ok;
}

// ==================== 本机温控（不等待网络/电脑）====================
void runLocalControl() {
    unsigned long now = millis();
    // 关机闩锁优先于任何自动、手动、看护、最短运行保护。
    if (rebootRequested || !controlTaskReady) {
        stopWater(now); stopFan(now); controlRelays();
        return;
    }
    if (fanManual != 0 && (unsigned long)(now - fanManualAt) >= manualLeaseMs) {
        fanManual = 0; stateRevision++;
    }
    if (waterManual != 0 && !waterUnlockHold && (unsigned long)(now - waterManualAt) >= manualLeaseMs) {
        // 强制喷水租约到期且仍在喷：确定性停水并锁定，不拿点击时刻与实际启动时刻作近似比较。
        bool expiredOn = waterManual == 1;
        waterManual = 0; stateRevision++;
        if (expiredOn && waterOn) {
            stopWater(now);
            watchdogWaterForceClosed = true; persistWaterLock();
        }
    }
    updateFanRest(now);
    if (networkChangeHoldStarted && (unsigned long)(now - networkChangeHoldAt) >= networkChangeHoldMs) {
        networkChangeHoldStarted = false; stateRevision++;
    }
    bool networkHold = networkChangeHolding(now);
    if (networkHold && waterManual == 0) pauseAutoWater(now);
    bool neverReceived = !tempReceived;
    bool lost = tempReceived && (unsigned long)(now - lastTempReceived) >= tempTimeout;
    bool invalidConfirmed = tempReceived && !sensorValid && (unsigned long)(now - lastTempReceived) >= invalidGraceMs;
    bool bootWaiting = neverReceived && esp_timer_get_time() < (int64_t)startupGraceMs * 1000LL;
    // UI立即标无效；看护决策用独立去抖条件，绝不把dataTimeout直接当启动看护开关。
    dataTimeout = neverReceived || lost || !sensorValid;
    if (!networkHold && !bootWaiting && (neverReceived || lost || invalidConfirmed) && !watchdogActive) enterWatchdog(now);

    // 先处理正常自动周期结束，再执行统一连续喷水硬上限。
    // 配置为30分钟时正常周期结束不锁定；其它模式超时必须锁定。
    if ((waterOn || waterAutoPaused) && waterManual == 0 &&
        waterCycleRunMs(now) >= (unsigned long)waterDurationMin * 60000UL) stopWater(now);
    if (waterOn && (unsigned long)(now - waterStartTime) >= watchdogWaterTimeout) {
        stopWater(now); watchdogWaterForceClosed = true; persistWaterLock();
        Serial.println(">> 水帘连续喷水达到30分钟硬上限，停止并锁定；请独立解锁");
    }
    if (waterLockDirty && (unsigned long)(now - lastLockPersistAt) >= 5000) persistWaterLock();
    updateControl();
    controlRelays();
}

void receiveSensorSamples() {
    ReceivedSample sample;
    // 有界工作：每轮最多处理4包，防止广播噪声饿死网页/控制。
    for (int n = 0; sensorRxQueue && n < 4 && xQueueReceive(sensorRxQueue, &sample, 0) == pdTRUE; ++n) {
        if (sensorIdentityKnown && memcmp(selectedSensorMac, sample.mac, 6) != 0) {
            // 原节点长时间一个包都没有时允许重新选身份：换检测板/换探头后不用整机重启。
            // 只在"沉默超过 sensorReselectMs"时换，旁边设备抢一包顶不掉正在工作的节点。
            uint64_t nowMs = (uint64_t)esp_timer_get_time() / 1000ULL;
            bool stale = sensorReceivedMs > 0 && nowMs > sensorReceivedMs &&
                         (nowMs - sensorReceivedMs > sensorReselectMs);
            if (!stale) continue;
            Serial.println(">> 原检测节点长时间无数据，允许重新选择传感器身份");
            sensorIdentityKnown = false;
            sensorBootId = 0;
            lastSensorSequence = 0;
        }
        if (!sensorIdentityKnown) {
            memcpy(selectedSensorMac, sample.mac, 6);
            sensorIdentityKnown = true;
        } else if (sensorBootId == sample.data.bootId) {
            int32_t delta = (int32_t)(sample.data.seq - lastSensorSequence);
            if (delta <= 0) { sensorDuplicateTotal++; continue; }
            if (delta > 1) sensorMissingTotal += (uint32_t)delta - 1;
        }
        sensorBootId = sample.data.bootId;
        lastSensorSequence = sample.data.seq;
        sensorReceivedMs = sample.receivedMs;
        sensorError = sample.data.error;
        bool sampleValid = sample.data.valid == 1 && sensorError == 0 &&
                           validFloat(sample.data.temp) && sample.data.temp >= -55.0f && sample.data.temp <= 125.0f;
        // 用户选择：85°C在本现场始终按异常值处理，持续85不能刷新最后有效读数。
        bool is85 = sampleValid && fabsf(sample.data.temp - 85.0f) < 0.01f;
        if (is85) { sampleValid = false; sensorError = 4; }
        sensorValid = sampleValid;
        if (!sensorValid && sensorError == 0) sensorError = 3;
        if (sensorValid) {
            currentTemp = sample.data.temp;
            lastTempReceived = (unsigned long)sample.receivedMs;
            tempReceived = true;
        }
        runLocalControl();
    }
}

// ==================== 失联看护逻辑（降温场景）====================

// 只在刚进入失联时调用。这里不直接 stopWater()：
// 若本轮 updateControlWatchdog 接着因 waterManual==1 又 startWater()，
// 水帘会先被"停"再被"开"，waterStartTime 被清零，30 分钟上限就永远跑不到。
// 真正的最终状态统一由 updateControlWatchdog 计算，物理输出只在函数返回后写一次。
void enterWatchdog(unsigned long now) {
    watchdogActive = true;
    watchdogCycleStart = now;
    Serial.println(">> 温度数据超时: 转入失联看护（水帘按手动/安全策略处理，无温度依据暂停自动决策）");
    if (watchdogMode == 1) {
        Serial.println(">> 看护策略: 自动通风；启停遵守同一套风扇定时休息设置");
    } else {
        Serial.println(">> 看护策略: 仅保留手动控制，不自动通风");
    }
}

// 数据恢复时调用：清除看护状态，交回自动逻辑
void exitWatchdog(unsigned long now) {
    if (!watchdogActive) return;
    watchdogActive = false;
    watchdogCycleStart = 0;
    // 恢复测温不等于用户重新授权喷水；保留30分钟超时锁定。
    // 只有独立“解除锁定并保持关闭”操作才解除此锁定。
    // 测温恢复只交回温控，不能清除尚未完成的定时休息。
    Serial.println(">> 温度数据已恢复: 退出失联看护，恢复自动控制");
}

// 失联期间的控制：手动指令仍然有效，自动决策因缺少可靠温度而暂停
void updateControlWatchdog(unsigned long now) {
    if (waterAutoPaused) stopWater(now); // 确认失联后结束暂停周期
    // 日程中途失效（关掉总开关、跨过结束日期、时间失去同步）→ 立即停掉正在喷洒的水帘。
    // 正常路径有同样的兜底，这里补上，否则失联期间最多会多喷到 watchdogWaterTimeout（30 分钟）。
    if (waterOn && !waterCurtainAllowed()) {
        stopWater(now);
        Serial.println(">> 失联看护: 水帘日程已失效，立即关闭水帘");
    }

    // 失联期间手动手动关闭水帘是明确的用户意图，直接执行
    if (waterManual == 2) {
        if (waterOn) {
            stopWater(now);
            Serial.println(">> 失联看护: 手动关闭水帘");
        }
    } else if (watchdogWaterForceClosed) {
        // 已被看护逻辑强制关闭，等待用户在网页重新设置后才可能再次开启
        if (waterOn) stopWater(now);
    } else if (waterManual == 1) {
        // 同样受水帘日程约束（总开关/日期范围/时间未同步时不开）
        if (!waterOn && waterCurtainAllowed()) {
            startWater(now);
            Serial.println(">> 失联看护: 手动开启水帘（受看护时长上限约束）");
        }
    } else if (waterOn) {
        // 自动模式下水帘不该在失联期间运行
        stopWater(now);
    }

    // 看护也遵守用户同一套定时休息规则。关闭定时休息时不再另加30/5分钟周期。
    unsigned long wdtMinRunMin = fanMode == 1 ? (unsigned long)fanHoldTimeMin : (unsigned long)minRunTimeMin;
    controlFan(watchdogMode == 1, false, fanManual == 1, fanManual == 2,
               watchdogMode == 0, fanMinOffTime, wdtMinRunMin);
}

// ==================== 温控逻辑核心 ====================

void updateControl() {
    unsigned long now = millis();

    // 上电宽限期：首包到达前保持输出断开，既不进看护自动通风，也不跑自动决策。
    // 这正是"每次断电恢复/远程 reboot 风扇都至少跑一轮"的根因修复。
    if (!tempReceived && esp_timer_get_time() < (int64_t)startupGraceMs * 1000LL) {
        if (waterOn) stopWater(now);
        if (fanOn) stopFan(now);
        return;
    }

    // 只有确认失效才进入看护；短暂坏包期间不使用旧温度做新的自动决策。
    if (tempReceived && !dataTimeout) exitWatchdog(now);
    if (watchdogActive) {
        updateControlWatchdog(now);
        return;
    }
    if (dataTimeout) {
        // 单次坏包只冻结自动风扇意图，不启动自动看护通风；自动水帘立即暂停。
        controlFan(fanOn, false, fanManual == 1, fanManual == 2, false, 0,
                   fanMode == 1 ? fanHoldTimeMin : minRunTimeMin);
        if (!waterCurtainAllowed() || watchdogWaterForceClosed || (waterManual == 0 && !fanOn)) stopWater(now);
        else if (waterManual == 1) startWater(now);
        else if (waterManual == 0) pauseAutoWater(now);
        else stopWater(now);
        return;
    }
    // 自动控制（非手动模式）
    bool autoWater = (waterManual == 0);
    // 水帘日程：总开关关掉、日期范围外、或时间未同步时，水帘一律不工作（手动强制开启也会被拦下）
    bool waterAllowed = waterCurtainAllowed();

    // ── 排风扇：全部启停都交给状态机，保证最短运行/最短停机不会被绕过 ──
    // 按需启停模式：温度 ≥ 上限开、≤ 下限停。
    // 连续运行模式（机房）：温度 ≥ 上限开，之后一直运行到温度比下限还低 margin 度才停，
    //   且一次至少连续运行 fanHoldTimeMin 分钟 —— 房间本身就是持续热源，短周期吹风既伤电机又没效果。
    //   可选定时硬休息由 updateFanRest 统一执行，不受模式、温度或最短运行时间影响。
    bool continuousFan = (fanMode == 1);
    float fanStopBelow = continuousFan ? (effectiveLow - (float)fanReleaseMargin) : effectiveLow;
    unsigned long fanMinRunMin = continuousFan ? (unsigned long)fanHoldTimeMin
                                               : (unsigned long)minRunTimeMin;
    // 停机条件走“惰性”语义：只要不需要停，状态机就不会停；需要停时它仍会先校验最短运行时间
    bool fanWantOn = fanOn ? (currentTemp > fanStopBelow) : (currentTemp >= effectiveHigh);
    controlFan(fanWantOn,
               currentTemp >= effectiveHigh + overheatBypassDelta,
               fanManual == 1, fanManual == 2, false, 0, fanMinRunMin);
    if (waterAutoPaused && (!autoWater || !waterAllowed || !fanOn || currentTemp <= fanStopBelow)) stopWater(now);

    // ── 水帘按“润湿/干燥”周期补湿 ──
    // 判据跟随“排风扇是否正在降温”，而不是温度是否仍高于有效上限：
    // 目标区间 30~35°C 时，温度降到 35°C 以下风扇仍在运行，水帘也必须继续 2/20 循环补湿
    // （否则风扇还在转、水帘却提前停了，降温能力直接掉一半——持续高温下尤其明显）。
    // 风扇一旦停机，上面的 stopWater 会立即关掉水帘，所以这里无需再判温度。
    if (fanOn && currentTemp > fanStopBelow && waterAllowed && !watchdogWaterForceClosed) {
        if (autoWater && !networkChangeHolding(now) && !waterOn && waterCanAutoStart(now)) {
            startWater(now);
            Serial.printf(">> 开启水帘润湿%d分钟，关闭后%d分钟再补湿\n",
                waterDurationMin, waterDryIntervalMin);
        }
    }

    // 水帘手动控制（同样受日程约束；被拦下时打印原因，避免"点了没反应"）
    if (waterManual == 1) {
        if (!waterAllowed) {
            static unsigned long lastBlockMsg = 0;
            if (now - lastBlockMsg > 60000UL) {
                lastBlockMsg = now;
                if (!waterCurtainEnabled) {
                    Serial.println(">> 水帘已被总开关禁用，手动开启未生效（可在参数设置里打开）");
                } else if (!clockSynced()) {
                    Serial.println(">> 时间未同步，水帘按保守策略禁用（等 NTP 同步后自动恢复）");
                } else {
                    Serial.printf(">> 今天不在水帘启用日期范围内（%s ~ %s），手动开启未生效\n",
                        waterEnableFrom.length() ? waterEnableFrom.c_str() : "不限",
                        waterEnableTo.length() ? waterEnableTo.c_str() : "不限");
                }
            }
        } else if (!waterOn && !watchdogWaterForceClosed) {
            startWater(now);
            Serial.println(">> 手动开启水帘");
        }
    } else if (waterManual == 2) {
        if (waterOn) { stopWater(now); Serial.println(">> 手动关闭水帘"); }
    }

    // 日程中途失效（例如总开关被关、跨过结束日期）→ 立即停掉正在运行的水帘
    if (waterOn && !waterAllowed) {
        stopWater(now);
        Serial.println(">> 水帘日程已失效: 关闭水帘");
    }

    // ── 水帘单次润湿结束 ──
    if (waterOn && autoWater && (waterCycleRunMs(now) >= (unsigned long)waterDurationMin * 60000UL)) {
        stopWater(now);
        Serial.printf(">> 水帘润湿%d分钟: 自动关闭，%d分钟后再次补湿\n",
            waterDurationMin, waterDryIntervalMin);
    }

    // ── 温度已回落到目标区间：停止继续喷水。
    // 用与风扇同一套迟滞判据，避免“风扇还在转、水帘却已经停了”的不一致。
    // 排风扇是否停机由状态机按最短运行时间决定，这里只管水帘。──
    if (autoWater && waterOn && currentTemp <= fanStopBelow) {
        stopWater(now);
        Serial.printf(">> 温度%.1f°C 已回落至目标区间: 关闭水帘，停止继续润湿\n", currentTemp);
    }

    // 排风扇已停、水帘又不是用户明确强制开启时，统一在这里关水。
    // 放在本轮所有启动/停止决策之后，避免"先停水再手动开水"把连续运行计时清零。
    if (!fanOn && waterOn && waterManual != 1) {
        stopWater(now);
        Serial.println(">> 排风扇已停止: 关闭水帘");
    }
}

// ==================== 继电器控制 ====================

// 把"逻辑上要开/要关"翻译成实际输出电平。所有写继电器的出口都必须走这里，
// 这样切换触发极性只需要改 RELAY_ACTIVE_LOW 一个地方，不会漏掉某一处对调。
int relayLevel(bool on) {
#if RELAY_ACTIVE_LOW
    return on ? LOW : HIGH;
#else
    return on ? HIGH : LOW;
#endif
}

void controlRelays() {
    digitalWrite(RELAY_FAN, relayLevel(fanOn && !fanResting && !rebootRequested && controlTaskReady));
    digitalWrite(RELAY_WATER, relayLevel(waterOn && (waterManual != 0 || !networkChangeHolding(millis())) && !rebootRequested && controlTaskReady));
}

// 两个任务均可处理重启；共享闩锁防止重复执行，释放状态锁后再等待/复位。
bool rebootInProgress = false;
void serviceReboot() {
    {
        StateGuard guard;
        if (!rebootRequested || rebootInProgress || (unsigned long)(millis() - rebootRequestedAt) < 1000) return;
        rebootInProgress = true;
        stopWater(millis()); stopFan(millis()); controlRelays();
    }
    delay(100);
    ESP.restart();
}

// ==================== WiFi 连接 ====================

bool wifiConnecting = false;
unsigned long wifiAttemptStarted = 0;
bool wifiStopping = false;
unsigned long wifiStopPolledAt = 0;
unsigned long wifiStopStartedAt = 0;
const unsigned long wifiStopTimeoutMs = 5000;
uint32_t wifiStopTimeoutTotal = 0;
esp_err_t wifiStopError = ESP_OK;
// 停止阶段三步各自的返回码；只在 STOPPING 轮询里更新，供超时日志精确定位。
esp_err_t lastStopErrDisconnect = ESP_OK, lastStopErrScan = ESP_OK, lastStopErrChannel = ESP_OK;
void initLocalTimeZone() {
    setenv("TZ", "CST-8", 1);
    tzset();
}
void setupTime() {
    configTime(8 * 3600, 0, "ntp.aliyun.com", "pool.ntp.org");
}
void setupWiFi() {
    WiFi.persistent(false);
    WiFi.setAutoReconnect(false); // 关闭常规自动重连；核心仍可能额外重试首次断开一次
    WiFi.mode(WIFI_STA);
    networkPortal.begin();
    wifiConnecting = networkPortal.beginConnection();
    wifiAttemptStarted = millis();
    if (!wifiConnecting) { networkPortal.startFallback(networkPortal.stationDisconnected() ? fallbackApChannel : (uint8_t)WiFi.channel()); lastWiFiCheck = millis(); }
}
void maintainWiFi() {
    unsigned long now = millis();
    networkPortal.tick();
    if (networkPortal.requested() && !wifiStopping) {
        wifiStopping = true; wifiConnecting = false; wifiRouterOk = false;
        wifiStopError = esp_wifi_disconnect(); wifiStopPolledAt = wifiStopStartedAt = now;
    }
    if (wifiStopping) {
        if ((unsigned long)(now - wifiStopStartedAt) >= wifiStopTimeoutMs) {
            wifiStopping = wifiConnecting = false; lastWiFiCheck = now;
            wifiStopTimeoutTotal++;
            networkPortal.abortChange("停止/切信道超时：取消本次网络尝试并保留已保存配置；驱动是否停止尚未确认，稍后重试");
            networkPortal.startFallback((uint8_t)WiFi.channel()); // 不在驱动仍连接时强制切到信道1
            Serial.printf("WiFi停止超时，退出STOPPING | disconnect=%d scan_stop=%d set_channel=%d | last=%d sta=%d ch=%d\n", (int)lastStopErrDisconnect, (int)lastStopErrScan, (int)lastStopErrChannel, (int)wifiStopError, (int)WiFi.status(), (int)WiFi.channel());
            return;
        }
        if (now - wifiStopPolledAt < 100) return;
        wifiStopPolledAt = now;
        // 首次配网时STA本来就没有关联、也没在扫描，3.x下 disconnect()/scan_stop() 会返回
        // ESP_FAIL(-1) 等非零值。这些只表示“没有可停的对象”，不是致命错误；若据此提前
        // return，每100ms都卡在同一步，5秒后必然超时并把换网请求作废（首次配网必现）。
        // 真正的前置条件是“已无关联”，一律以 stationDisconnected() 为准。
        const esp_err_t disconnected = esp_wifi_disconnect();
        const esp_err_t scanStopped = esp_wifi_scan_stop();
        lastStopErrDisconnect = disconnected;
        lastStopErrScan = scanStopped;
        wifiStopError = (disconnected != ESP_OK && disconnected != ESP_ERR_WIFI_NOT_CONNECT) ? disconnected : scanStopped;
        if (!networkPortal.stationDisconnected()) { wifiStopError = ESP_ERR_WIFI_STATE; return; }
        networkPortal.startFallback();
        lastStopErrChannel = esp_wifi_set_channel(fallbackApChannel, WIFI_SECOND_CHAN_NONE);
        wifiStopError = lastStopErrChannel;
        // 已在目标信道时 esp_wifi_set_channel() 可能返回 ESP_FAIL；信道没变就不算失败，
        // 以实际信道为准，否则会为了“切到当前信道”白白等到5秒超时。
        if (lastStopErrChannel != ESP_OK && WiFi.channel() != fallbackApChannel) return;
        wifiStopping = false;
        if (networkPortal.requested()) {
            networkPortal.consumeRequest();
            if (networkPortal.ssid()[0]) {
                wifiConnecting = networkPortal.beginConnection(); wifiAttemptStarted = now;
            }
        }
        lastWiFiCheck = now;
        return;
    }
    if (WiFi.status() == WL_CONNECTED) {
        if (networkPortal.needsTrialAttempt() && now - lastWiFiCheck >= wifiCheckInterval) {
            wifiStopping = true; wifiConnecting = wifiRouterOk = false;
            wifiStopPolledAt = wifiStopStartedAt = now; wifiStopError = esp_wifi_disconnect();
            return;
        }
        if (!wifiRouterOk) {
            wifiRouterOk = true;
            wifiConnecting = false;
            setupTime();
            Serial.printf("路由器已连接 信道%d 地址http://%s:80/\n", WiFi.channel(), WiFi.localIP().toString().c_str());
        }
        return;
    }
    wifiRouterOk = false;
    if (wifiConnecting) {
        if (now - wifiAttemptStarted < 15000) return;
        // 先异步取消连接/扫描，确认停止后才设置ESP-NOW备用信道。
        wifiStopping = true; wifiStopPolledAt = wifiStopStartedAt = now; wifiStopError = esp_wifi_disconnect();
        wifiConnecting = false;
        lastWiFiCheck = now;
        return;
    }
    if (now - lastWiFiCheck >= wifiCheckInterval) {
        if (!networkPortal.ssid()[0]) { lastWiFiCheck = now; networkPortal.startFallback(); return; }
        wifiConnecting = networkPortal.beginConnection();
        wifiAttemptStarted = now;
        lastWiFiCheck = now;
    }
}

// ==================== ESP-NOW 初始化 ====================

bool espNowRxInitialized = false, espNowRxReady = false, espNowRxAttempted = false;
uint32_t espNowRxAttemptAt = 0, espNowRxAttempts = 0;
esp_err_t espNowRxError = ESP_OK;
void maintainESPNow(uint32_t now) {
    if (espNowRxReady || (espNowRxAttempted && (uint32_t)(now - espNowRxAttemptAt) < 30000)) return;
    espNowRxAttempted = true; espNowRxAttemptAt = now; espNowRxAttempts++;
    if (!espNowRxInitialized) {
        espNowRxError = esp_now_init();
        if (espNowRxError != ESP_OK) { Serial.printf("控制板ESP-NOW初始化失败=%d，30秒后重试\n", (int)espNowRxError); return; }
        espNowRxInitialized = true;
    }
    espNowRxError = esp_now_register_recv_cb(onReceive);
    if (espNowRxError != ESP_OK) {
        if (espNowRxError == ESP_ERR_ESPNOW_NOT_INIT) espNowRxInitialized = false;
        Serial.printf("ESP-NOW接收回调登记失败=%d，30秒后重试\n", (int)espNowRxError); return;
    }
    espNowRxReady = true;
    Serial.println("ESP-NOW接收已就绪，等待温度数据");
}
void setupESPNow() { maintainESPNow((uint32_t)millis()); }

// ==================== Web 服务器 ====================

void setupWebServer() {
    networkPortal.setChangeStartHandler(beginNetworkChangeHold);
    server.on("/", HTTP_GET, []() { if (networkPortal.authorize()) handleRoot(); });
    server.on("/config", HTTP_GET, []() {
        if (networkPortal.authorize()) { String page = getConfigPage(); if (!page.length()) { server.send(503, "text/plain; charset=utf-8", "网页内存不足，未生成完整参数页；请稍后重试"); return; } server.send(200, "text/html; charset=utf-8", page); }
    });
    server.on("/config", HTTP_POST, []() { if (networkPortal.authorize(true)) handleConfig(); });
    server.on("/status", HTTP_GET, []() { if (networkPortal.authorize()) handleStatus(); });
    server.on("/water/unlock", HTTP_POST, []() { if (networkPortal.authorize(true)) handleWaterUnlock(); });
    server.on("/history", HTTP_GET, []() { server.send(410, "application/json", "{\"error\":\"history disabled\"}"); });
    server.on("/restart", HTTP_POST, []() {
        if (!networkPortal.authorize(true)) return;
        StateGuard guard;
        if (rebootRequested) { guard.unlock(); server.send(409, "text/plain; charset=utf-8", "重启已安排，请勿重复提交"); return; }
        rebootRequested = true; rebootRequestedAt = millis();
        stopWater(rebootRequestedAt); stopFan(rebootRequestedAt); controlRelays();
        guard.unlock(); // 继电器先断开，发送202即使遇慢客户端也不会影响关闭/重启
        server.send(202, "application/json", "{\"ok\":true,\"restarting\":true}");
    });
    server.begin();
    Serial.println("Web 服务器已启动");
}

// ==================== 状态 JSON API ====================

String buildStatusJson() {
    // 无线驱动调用放在状态锁之外，不让网络查询占住控制任务的锁。
    int rssi = WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0;
    String localIp = WiFi.localIP().toString();
    StateGuard guard;
    unsigned long now = millis();
    unsigned long fanRunMin = fanOn ? (now - fanStartTime) / 60000UL : 0;
    unsigned long waterRunMin = waterOn ? (now - waterStartTime) / 60000UL : 0;

    // 0=数据正常 1=已超时（看护中） 2=尚未收到过数据
    int dataState = 0;
    if (!tempReceived) dataState = 2;
    else if (dataTimeout) dataState = 1; // 包括无效读数确认期，与wdtOn分开

    // 看护总时长（含排风扇休息期间也持续计时，便于判断检测节点已离线多久）
    unsigned long watchdogCycleMin = (watchdogActive && watchdogCycleStart > 0)
        ? (now - watchdogCycleStart) / 60000UL : 0;
    // 排风扇本轮连续运行时长；停机冷却期间显示上一轮已运行满的时长
    unsigned long watchdogFanRunMin = 0;
    if (watchdogActive) {
        if (fanOn) {
            watchdogFanRunMin = (now - fanStartTime) / 60000UL;
        } else {
            watchdogFanRunMin = fanLastRunMs / 60000UL;
        }
    }

    // ── 给前端"还要多久动作"用的剩余秒数 ──
    // 由设备算好再下发，而不是让网页自己推：网页只能看到"运行了几分钟"，
    // 推不出"本轮最少要跑多久"，算出来的倒计时会是错的。
    long fanStopInSec = 0;
    if (fanOn) {
        unsigned long minRunMs = (fanMode == 1)
            ? (unsigned long)fanHoldTimeMin * 60000UL
            : (unsigned long)minRunTimeMin * 60000UL;
        unsigned long runMs = now - fanStartTime;
        if (runMs < minRunMs) fanStopInSec = (long)((minRunMs - runMs) / 1000UL);
    }
    unsigned long fanRestInSec = 0;
    unsigned long fanLimitInSec = 0;
    if (fanResting) {
        unsigned long duration = (unsigned long)fanRestMinutes * 60000UL;
        unsigned long age = now - fanRestStartedAt;
        fanRestInSec = age < duration ? (duration - age + 999) / 1000UL : 0;
    } else if (fanRestEnabled && fanOn) {
        unsigned long limit = (unsigned long)fanMaxHoldMin * 60000UL;
        unsigned long age = now - fanStartTime;
        fanLimitInSec = age < limit ? (limit - age + 999) / 1000UL : 0;
    }
    long waterDryInSec = 0;
    if (!waterOn && !waterAutoPaused && waterCurtainAllowed() && waterHasRun) {
        unsigned long need = (unsigned long)waterDryIntervalMin * 60000UL;
        unsigned long since = now - waterLastStopTime;
        if (since < need) waterDryInSec = (long)((need - since) / 1000UL);
    }

    // ── 当前是谁在控制 ──
    // 0=自动  1=手动强制开  2=手动强制关  3=失联看护
    int ctrlBy = 3;
    if (!watchdogActive) {
        if (fanManual != 0 || waterManual != 0) ctrlBy = 1;
        else ctrlBy = 0;
    }

    String json;
    json.reserve(1800);
    json = "{";
    json += "\"temp\":" + String(currentTemp, 1) + ",";
    json += "\"fan\":" + String(fanOn ? 1 : 0) + ",";
    json += "\"water\":" + String(waterOn ? 1 : 0) + ",";
    json += "\"fanRun\":" + String(fanRunMin) + ",";
    json += "\"waterRun\":" + String(waterRunMin) + ",";
    json += "\"timeout\":" + String(dataTimeout ? 1 : 0) + ",";
    json += "\"dataState\":" + String(dataState) + ",";
    int64_t bootUs = esp_timer_get_time();
    bool startupGrace = !tempReceived && bootUs < (int64_t)startupGraceMs * 1000LL;
    json += "\"startupGrace\":" + String(startupGrace ? 1 : 0) + ",";
    json += "\"startupGraceIn\":" + String(startupGrace ? (unsigned long)(((int64_t)startupGraceMs * 1000LL - bootUs + 999999LL) / 1000000LL) : 0UL) + ",";
    json += "\"clockOk\":" + String(clockSynced() ? 1 : 0) + ",";
    json += "\"wdtOn\":" + String(watchdogActive ? 1 : 0) + ",";
    json += "\"wdtFanRun\":" + String(watchdogFanRunMin) + ",";
    json += "\"wdtCycle\":" + String(watchdogCycleMin) + ",";
    json += "\"wdtFanLimit\":" + String(fanRestEnabled ? fanMaxHoldMin : 0) + ",";
    json += "\"wdtWaterClosed\":" + String(watchdogWaterForceClosed ? 1 : 0) + ",";
    json += "\"wtAllowed\":" + String(waterCurtainAllowed() ? 1 : 0) + ",";
    json += "\"wtEnabled\":" + String(waterCurtainEnabled ? 1 : 0) + ",";
    json += "\"wtFrom\":\"" + (parseDateKey(waterEnableFrom) ? waterEnableFrom : String("")) + "\",";
    json += "\"wtTo\":\"" + (parseDateKey(waterEnableTo) ? waterEnableTo : String("")) + "\",";
    json += "\"targetMin\":" + String(targetTempMin, 6) + ",";
    json += "\"targetMax\":" + String(targetTempMax, 6) + ",";
    json += "\"effHigh\":" + String(effectiveHigh, 6) + ",";
    json += "\"effLow\":" + String(effectiveLow, 6) + ",";
    json += "\"waterDur\":" + String(waterDurationMin) + ",";
    json += "\"waterDry\":" + String(waterDryIntervalMin) + ",";
    json += "\"minRun\":" + String(minRunTimeMin) + ",";
    json += "\"fanMode\":" + String(fanMode) + ",";
    json += "\"fanHold\":" + String(fanHoldTimeMin) + ",";
    json += "\"fanRelM\":" + String(fanReleaseMargin) + ",";
    json += "\"wdtMode\":" + String(watchdogMode) + ",";
    json += "\"fanStopBelow\":" + String(effectiveLow - (fanMode == 1 ? (float)fanReleaseMargin : 0.0f), 6) + ",";
    json += "\"fanMaxHold\":" + String(fanMaxHoldMin) + ",";
    json += "\"fanMan\":" + String(fanManual) + ",";
    json += "\"waterMan\":" + String(waterManual) + ",";
    json += "\"fanStopIn\":" + String(fanStopInSec) + ",";
    json += "\"waterDryIn\":" + String(waterDryInSec) + ",";
    json += "\"ctrlBy\":" + String(ctrlBy) + ",";
    json += "\"fanRunSec\":" + String(fanOn ? (now - fanStartTime) / 1000UL : 0) + ",";
    json += "\"waterRunSec\":" + String(waterOn ? (now - waterStartTime) / 1000UL : 0);
    json += ",\"sensorMissing\":" + String(sensorMissingTotal);
    json += ",\"standalone\":true,\"historyEnabled\":false";
    json += ",\"configRevision\":" + String(configRevision);
    json += ",\"stateRevision\":" + String(stateRevision);
    json += ",\"fanRestEnabled\":" + String(fanRestEnabled ? 1 : 0);
    json += ",\"fanRestMinutes\":" + String(fanRestMinutes);
    json += ",\"fanResting\":" + String(fanResting ? 1 : 0);
    json += ",\"fanRestIn\":" + String(fanRestInSec);
    json += ",\"fanLimitIn\":" + String(fanLimitInSec);
    json += ",\"fanLastRunSec\":" + String(fanLastRunMs / 1000UL);
    json += ",\"waterPaused\":" + String(waterAutoPaused ? 1 : 0);
    json += ",\"waterCycleRunSec\":" + String(waterCycleRunMs(now) / 1000UL);
    json += ",\"sensorDuplicate\":" + String(sensorDuplicateTotal);
    json += ",\"controlStackMinBytes\":" + String(controlStackMinBytes);
    json += ",\"rssi\":" + String(rssi);
    json += ",\"ip\":\"" + localIp + "\"";
    json += ",\"sensorAgeSec\":" + String(tempReceived ? (unsigned long)((now - lastTempReceived) / 1000UL) : 0);
    json += ",\"rxDropped\":" + String((uint32_t)sensorRxDropped);
    json += ",\"sensorValid\":" + String(sensorValid ? 1 : 0);
    json += ",\"sensorError\":" + String(sensorError);
    json += ",\"espNowReady\":" + String(espNowRxReady ? 1 : 0);
    json += ",\"espNowError\":" + String(espNowRxError);
    json += ",\"espNowAttempts\":" + String(espNowRxAttempts);
    json += ",\"wifiStopTimeouts\":" + String(wifiStopTimeoutTotal);
    json += ",\"wifiStopError\":" + String(wifiStopError);
    json += ",\"networkHold\":" + String(networkChangeHolding(now) ? 1 : 0);
    json += ",\"networkHoldIn\":" + String(networkChangeHolding(now) ? (networkChangeHoldMs - (unsigned long)(now - networkChangeHoldAt) + 999UL) / 1000UL : 0);
    json += ",\"invalidPending\":" + String(dataTimeout && tempReceived && !watchdogActive ? 1 : 0);
    json += ",\"configStorageError\":" + String(configStorageError ? 1 : 0);
    json += ",\"waterLockStorageError\":" + String(waterLockStorageError ? 1 : 0);
    json += ",\"waterUnlockHold\":" + String(waterUnlockHold ? 1 : 0);
    json += ",\"restarting\":" + String(rebootRequested ? 1 : 0);
    json += ",\"controlTaskReady\":" + String(controlTaskReady ? 1 : 0);
    json += ",\"fanManualIn\":" + String(fanManual && (unsigned long)(now - fanManualAt) < manualLeaseMs ? (manualLeaseMs - (unsigned long)(now - fanManualAt)) / 1000UL : 0);
    json += ",\"waterManualIn\":" + String(waterManual && !waterUnlockHold && (unsigned long)(now - waterManualAt) < manualLeaseMs ? (manualLeaseMs - (unsigned long)(now - waterManualAt)) / 1000UL : 0);
    json += ",\"csrf\":\"" + networkPortal.csrf() + "\"";
    json += "}";
    return json;
}

void handleStatus() {
    String json = buildStatusJson(); // 快照锁在返回时释放，再发送HTTP
    server.send(200, "application/json", json);
}

// ==================== 首页（仪表盘）====================

void handleRoot() {
    String page = getLiveControlPage(networkPortal.csrf());
    if (!page.length()) { server.send(503, "text/plain; charset=utf-8", "网页内存不足，未生成完整页面；本地控制继续运行，请稍后重试"); return; }
    server.send(200, "text/html; charset=utf-8", page);
}

// ==================== 本机参数页 ====================
String getConfigPage() {
    ConfigRecord view; uint32_t viewRevision;
    { StateGuard guard; view = captureConfig(); viewRevision = configRevision; }
    // 大页面拼接和全文替换全部在锁外，只在上面复制一次一致的参数快照。
    String page = deviceUiStart("温控参数", "config");
    if (!page.length()) return String();
    if (!deviceUiAppend(page, R"UICFG(<main id="main" tabindex="-1">
<div class="page-heading"><div><span class="eyebrow">设备设置 / 温控参数</span><h1>温控参数</h1><p class="subtitle">修改表单不会立即改变输出。保存经设备确认后才会应用。</p></div><a class="text-link" href="/">返回控制台</a></div>
<div class="settings-layout"><form class="settings-form" method="POST" action="/config">
<input type="hidden" name="csrf" value="__CSRF__"><input type="hidden" name="fullConfig" value="1"><input type="hidden" name="configRevision" value="__REV__">
<section class="panel settings-panel" id="temperature"><div class="numbered-heading"><span class="section-number">01</span><div><h2>温度区间</h2><p class="section-note">决定何时开始降温、何时结束。</p></div></div><div class="field-grid"><div class="field"><label>目标温度下限 (°C)</label><input type="number" name="targetMin" min="-40" max="80" step="any" value="__MIN__"><p class="hint">按需模式中，降至下限后停止自动喷水；风扇还需满足最短运行时间。</p></div><div class="field"><label>目标温度上限 (°C)</label><input type="number" name="targetMax" min="-40" max="80" step="any" value="__MAX__"><p class="hint">达到上限时，按保护条件启动风扇；水帘另受总开关、日程与锁定约束。</p></div></div><p class="inline-note">下限必须严格小于上限。可输入小数，允许范围为 −40～80°C。</p></section>
<section class="panel settings-panel" id="fan-settings"><div class="numbered-heading"><span class="section-number">02</span><div><h2>风扇运行</h2><p class="section-note">选择启停方式，并保留必要的运行保护。</p></div></div><div class="field-grid"><div class="field full"><label>运行模式</label><select name="fanMode"><option value="0" __MODE0__>按需启停 · 超过上限开、回到下限停</option><option value="1" __MODE1__>连续运行 · 适合持续热源</option></select><p class="hint">若上下限就是正常温度区间，选择按需启停。连续模式须降到“下限 − 迟滞”才允许停机。</p></div><div class="field"><label>按需模式最短运行 (分钟)</label><input type="number" name="minRun" min="1" max="1440" value="__MINRUN__"><p class="hint">默认5分钟。手动关闭一般也需等待；启用的定时休息与重启关机优先。</p></div><div class="field"><label>连续模式最短运行 (分钟)</label><input type="number" name="fanHold" min="1" max="1440" value="__HOLD__"><p class="hint">默认30分钟，仅连续模式使用。</p></div><div class="field"><label>连续模式停机迟滞 (°C)</label><input type="number" name="fanRelM" min="0" max="20" step="1" value="__MARGIN__"><p class="hint">需低于下限的温差。默认2°C，仅连续模式使用。</p></div><div class="field full"><label class="check-row"><input type="checkbox" name="fanRestEnable" value="1" __REST_ENABLED__><span><strong>启用风扇定时休息</strong><small>关闭：不执行定时休息；开启：到点必须休息，无论温度多高</small></span></label></div><div class="field"><label>连续运行多久后休息 (分钟)</label><input type="number" name="fanMaxH" min="1" max="1440" value="__MAXH__"><p class="hint">默认120分钟；自动、手动强制开、失联看护统一计时，仅开启休息规则时生效。</p></div><div class="field"><label>每次休息 (分钟)</label><input type="number" name="fanRestMin" min="1" max="1440" value="__REST_MIN__"><p class="hint">默认10分钟。休息结束后按当前温度和档位决定是否重启。</p></div></div><p class="inline-note warning">开启后定时休息优先于最短运行、过温旁路和手动强制开；高温也不会提前启动。关闭仅取消定时休息，正常温控停机和防频繁启动保护仍有效。请保留独立硬件过热保护。</p></section>
<section class="panel settings-panel" id="water-settings"><div class="numbered-heading"><span class="section-number">03</span><div><h2>水帘周期与日程</h2><p class="section-note">控制补湿节奏，同时限制不需要的喷水。</p></div></div><label class="check-row"><input type="checkbox" name="wtEnable" value="1" __ENABLED__><span><strong>启用水帘</strong><small>总开关同时约束自动与手动喷水</small></span></label><div class="field-grid" style="margin-top:22px"><div class="field"><label>单次自动润湿 (分钟)</label><input type="number" name="waterDur" min="1" max="30" value="__WET__"><p class="hint">默认2分钟，完成本轮润湿后自动关闭。</p></div><div class="field"><label>关闭后补湿间隔 (分钟)</label><input type="number" name="waterDry" min="1" max="1440" value="__DRY__"><p class="hint">默认20分钟，间隔结束且温度仍高时才补湿。</p></div><div class="field"><label>启用起始日期</label><input type="date" name="wtFrom" min="1970-01-01" max="2199-12-31" value="__FROM__"><p class="hint">留空表示不限制起始日期。</p></div><div class="field"><label>启用结束日期</label><input type="date" name="wtTo" min="1970-01-01" max="2199-12-31" value="__TO__"><p class="hint">含结束当天；不能早于起始日期。</p></div></div><p class="inline-note">日期按北京时间 UTC+8 判断。两端留空时不依赖互联网；设置了日期范围，需等待NTP校时后才允许喷水。</p><p class="inline-note warning">所有模式连续喷水最多30分钟。正常自动周期结束不锁定；手动强制喷水档位到期仍在喷水也会锁定。锁定后需到首页独立解锁。解锁不会喷水。</p></section>
<section class="panel settings-panel" id="watchdog-settings"><div class="numbered-heading"><span class="section-number">04</span><div><h2>测温失联时</h2><p class="section-note">没有可靠温度时，如何继续照看现场。</p></div></div><div class="field"><label>失联看护策略</label><select name="wdtMode"><option value="1" __WDT1__>自动通风降温 · 遵守风扇定时休息设置</option><option value="0" __WDT0__>仅保留手动控制 · 不自动通风</option></select><p class="hint">最后有效读数距今60秒，或明确无效且已达30秒后，才进入看护。单次坏包暂停自动喷水，不直接拉起看护风扇；首包前另有60秒上电宽限。</p></div><p class="inline-note warning">默认策略面向降温场景。防冻场景请选“仅保留手动控制”，并单独评估保护策略。</p></section>
<div class="commit-bar"><span class="commit-note">只保存参数，不覆盖首页手动档位</span><button type="submit">保存配置</button><p id="save-result" role="status" aria-live="polite"></p></div>
</form><aside class="aside" aria-label="表单预览与帮助"><section class="panel"><h2>当前表单预览</h2><dl class="preview-list"><div><dt>温度范围</dt><dd id="preview-range">等待表单</dd></div><div><dt>风扇策略</dt><dd id="preview-fan">等待表单</dd></div><div><dt>水帘周期</dt><dd id="preview-water">等待表单</dd></div><div><dt>日期条件</dt><dd id="preview-date">等待表单</dd></div></dl><p class="hint">这是尚待保存的表单内容。只有收到保存确认，才表示已应用。</p></section><section class="panel"><h2>本页内容</h2><nav class="aside-links" aria-label="设置分组"><a href="#temperature">01　温度区间</a><a href="#fan-settings">02　风扇运行</a><a href="#water-settings">03　水帘周期与日程</a><a href="#watchdog-settings">04　失联看护</a></nav><p class="hint">旧页面与设备参数冲突时会拒绝覆盖。遇到版本冲突，请重新打开设置页。</p></section></aside></div></main>
)UICFG")) return String();
    if (!deviceUiReplace(page, "__CSRF__", networkPortal.csrf())) return String();
    if (!deviceUiReplace(page, "__REV__", String(viewRevision))) return String();
    if (!deviceUiReplace(page, "__MIN__", String(view.low, 6))) return String();
    if (!deviceUiReplace(page, "__MAX__", String(view.high, 6))) return String();
    if (!deviceUiReplace(page, "__MINRUN__", String(view.minRun))) return String();
    if (!deviceUiReplace(page, "__HOLD__", String(view.fanHold))) return String();
    if (!deviceUiReplace(page, "__MARGIN__", String(view.fanRelM))) return String();
    if (!deviceUiReplace(page, "__MAXH__", String(view.fanMaxH))) return String();
    if (!deviceUiReplace(page, "__REST_MIN__", String(view.restMinutes))) return String();
    if (!deviceUiReplace(page, "__REST_ENABLED__", view.restEnabled ? "checked" : "", true)) return String();
    if (!deviceUiReplace(page, "__WET__", String(view.waterDur))) return String();
    if (!deviceUiReplace(page, "__DRY__", String(view.waterDry))) return String();
    if (!deviceUiReplace(page, "__MODE0__", view.fanMode == 0 ? "selected" : "", true)) return String();
    if (!deviceUiReplace(page, "__MODE1__", view.fanMode == 1 ? "selected" : "", true)) return String();
    if (!deviceUiReplace(page, "__WDT0__", view.wdtMode == 0 ? "selected" : "", true)) return String();
    if (!deviceUiReplace(page, "__WDT1__", view.wdtMode == 1 ? "selected" : "", true)) return String();
    if (!deviceUiReplace(page, "__ENABLED__", view.enabled ? "checked" : "", true)) return String();
    if (!deviceUiReplace(page, "__FROM__", parseDateKey(view.from) ? view.from : String(""), true)) return String();
    if (!deviceUiReplace(page, "__TO__", parseDateKey(view.to) ? view.to : String(""), true)) return String();
    if (!deviceUiAppend(page, deviceUiFooter())) return String();
    if (!deviceUiAppend(page, R"UICJS(<script>
(()=>{'use strict';const f=document.querySelector('form'),out=document.getElementById('save-result'),button=f.querySelector('button[type=submit]');let busy=false,editVersion=0;
const named=n=>f.elements.namedItem(n);f.querySelectorAll('input[type=number]').forEach(e=>{e.required=true;e.value=String(Number(e.value));});
f.querySelectorAll('input:not([type=hidden]),select').forEach(e=>{e.id='cfg-'+e.name;let label=e.previousElementSibling;if(label&&label.tagName==='LABEL')label.htmlFor=e.id;});
function validate(){for(const n of ['targetMin','targetMax','fanMaxH','wtTo'])named(n).setCustomValidity('');
if(Number(named('targetMin').value)>=Number(named('targetMax').value))named('targetMax').setCustomValidity('目标上限必须大于下限');
// 定时休息可短于最短运行时间，硬休息规则优先。
if(named('wtFrom').value&&named('wtTo').value&&named('wtFrom').value>named('wtTo').value)named('wtTo').setCustomValidity('结束日期不能早于起始日期');}
function edited(){editVersion++;validate();if(!busy){out.className='';out.textContent='有未保存的修改，点击保存后才会应用。';}}
f.addEventListener('input',edited);f.addEventListener('change',edited);
f.addEventListener('submit',async e=>{e.preventDefault();if(busy)return;validate();if(!f.reportValidity())return;busy=true;button.disabled=true;out.className='';out.textContent='正在保存，请勿关闭页面或重复提交…';const sentEdit=editVersion,data=new FormData(f);data.append('ajax','1');const abort=new AbortController(),timer=setTimeout(()=>abort.abort(),6000);
try{const response=await fetch('/config',{method:'POST',body:data,cache:'no-store',signal:abort.signal});const text=await response.text();if(!response.ok)throw new Error(text.slice(0,240)||'HTTP '+response.status);const result=JSON.parse(text);if(result.ok!==true||!Number.isInteger(result.configRevision))throw new Error('设备未确认保存');named('configRevision').value=String(result.configRevision);out.className=editVersion===sentEdit?'good':'';out.textContent=editVersion===sentEdit?'设置已保存并应用到控制板。手动档位未被本表单更改，实际输出仍受保护条件约束。':'本次提交已保存；提交后继续编辑的内容尚未保存，请核对后再次保存。';}
catch(error){out.className='bad';out.textContent='保存未确认：'+error.message+'。输入已保留；请核对设备当前设置，不要反复提交。';}
finally{clearTimeout(timer);busy=false;button.disabled=false;}});validate();})();

(()=>{const f=document.querySelector('form'),named=n=>f.elements.namedItem(n),value=n=>named(n).value;function update(){document.getElementById('preview-range').textContent=value('targetMin')+' ~ '+value('targetMax')+' °C';document.getElementById('preview-fan').textContent=(named('fanMode').value==='1'?'连续运行':'按需启停')+' · '+(named('fanRestEnable').checked?'连开'+named('fanMaxH').value+'分钟 / 休息'+named('fanRestMin').value+'分钟':'定时休息关闭');document.getElementById('preview-water').textContent=f.elements.namedItem('wtEnable').checked?value('waterDur')+' 分钟 / 间隔 '+value('waterDry')+' 分钟':'总开关已关闭';document.getElementById('preview-date').textContent=value('wtFrom')||value('wtTo')?(value('wtFrom')||'不限起始')+' 至 '+(value('wtTo')||'不限结束'):'不限日期';}f.addEventListener('input',update);f.addEventListener('change',update);update();})();</script></body></html>)UICJS")) return String();
    if (!deviceUiComplete(page)) return String();
    return page;
}

// ==================== 处理配置提交 ====================

void handleConfig() {
    StateGuard guard;
    uint32_t originalRevision = configRevision;
    float nextMin = targetTempMin;
    float nextMax = targetTempMax;
    int nextWaterDuration = waterDurationMin;
    int nextWaterDry = waterDryIntervalMin;
    int nextMinRun = minRunTimeMin;
    int nextWatchdogMode = watchdogMode;
    int nextFanMode = fanMode;
    int nextFanHold = fanHoldTimeMin;
    int nextFanRelM = fanReleaseMargin;
    int nextFanMaxH = fanMaxHoldMin;
    bool nextRestEnabled = fanRestEnabled;
    int nextRestMin = fanRestMinutes;
    bool nextWtEnable = waterCurtainEnabled;
    String nextWtFrom = waterEnableFrom;
    String nextWtTo = waterEnableTo;
    guard.unlock(); // 只复制快照；参数解析不持锁

    static const char* persistentArgs[] = {"targetMin", "targetMax", "waterDur", "waterDry", "minRun", "fanMode", "fanHold", "fanRelM", "fanMaxH", "wdtMode", "wtFrom", "wtTo", "wtEnable", "fanRestMin", "fanRestEnable"};
    bool persistentRequest = false;
    for (const char* name : persistentArgs) if (server.hasArg(name)) persistentRequest = true;
    bool hasFan = server.hasArg("fanMan"), hasWater = server.hasArg("waterMan");
    if (hasFan || hasWater) {
        if (persistentRequest || server.hasArg("fullConfig")) { server.send(400, "text/plain; charset=utf-8", "手动档位须单独提交，不能与持久参数混写"); return; }
        int fanValue = 0, waterValue = 0;
        for (const char* name : {"fanMan", "waterMan"}) {
            if (!server.hasArg(name)) continue;
            String value = server.arg(name);
            if (value.length() != 1 || value[0] < '0' || value[0] > '2') { server.send(400, "text/plain; charset=utf-8", "手动档位只允许0/1/2"); return; }
            if (strcmp(name, "fanMan") == 0) fanValue = value[0] - '0'; else waterValue = value[0] - '0';
        }
        guard.lock();
        if (rebootRequested || !controlTaskReady) { guard.unlock(); server.send(503, "text/plain; charset=utf-8", "控制未就绪或正在重启"); return; }
        if (hasWater && waterValue == 1 && watchdogWaterForceClosed) { guard.unlock(); server.send(409, "text/plain; charset=utf-8", "水帘已锁定，请先独立解锁"); return; }
        unsigned long now = millis();
        if (hasFan) { fanManual = fanValue; fanManualAt = now; }
        if (hasWater) {
            if (waterAutoPaused) stopWater(now);
            waterManual = waterValue; waterManualAt = now; waterUnlockHold = false;
        }
        stateRevision++; runLocalControl();
        String result = "{\"ok\":true,\"configRevision\":" + String(configRevision) + ",\"stateRevision\":" + String(stateRevision) + "}";
        guard.unlock(); server.send(200, "application/json", result); return;
    }
    if (!persistentRequest) { server.send(400, "text/plain; charset=utf-8", "没有可修改的设置"); return; }
    if (server.hasArg("fullConfig")) {
        if (server.arg("fullConfig") != "1") { server.send(400, "text/plain; charset=utf-8", "完整表单标记无效"); return; }
        for (const char* name : {"targetMin", "targetMax", "waterDur", "waterDry", "minRun", "fanMode", "fanHold", "fanRelM", "fanMaxH", "wdtMode", "wtFrom", "wtTo", "fanRestMin"}) {
            if (!server.hasArg(name)) { server.send(400, "text/plain; charset=utf-8", String("完整表单缺少字段：") + name); return; }
        }
        if (!server.hasArg("configRevision") || server.arg("configRevision") != String(originalRevision)) { server.send(409, "text/plain; charset=utf-8", "持久参数已变化，请重新打开参数页"); return; }
    }
    for (const char* name : {"wtEnable", "fanRestEnable"}) {
        if (server.hasArg(name) && server.arg(name) != "0" && server.arg(name) != "1") { server.send(400, "text/plain; charset=utf-8", String(name) + "只允许0或1"); return; }
    }

    // 先统一拦截"非数字"的数值参数。
    // 必要性：String::toInt()/toFloat() 对 "undefined"、"abc" 之类一律返回 0，
    // 而 0 往往正好落在合法区间内 —— 那样一个缺失或拼错的字段会**静默把参数改成 0**。
    // 实测踩过：仪表盘少了两个字段，点一次手动按钮就把 failMode 与 fanReleaseMargin 改成了 0。
    // 这里一次性覆盖所有数值参数，任何一处不是纯数字就整表拒绝，不留静默改值的余地。
    {
        static const char* numericArgs[] = {
            "targetMin", "targetMax", "waterDur", "waterDry", "minRun",
            "fanMode", "fanHold", "fanRelM", "fanMaxH", "wdtMode",
            "fanRestMin"
        };
        for (unsigned i = 0; i < sizeof(numericArgs) / sizeof(numericArgs[0]); i++) {
            if (server.hasArg(numericArgs[i]) && (server.arg(numericArgs[i]).length() > 16 || !isNumericArg(server.arg(numericArgs[i])))) {
                server.send(400, "text/plain; charset=utf-8",
                    String("参数 ") + numericArgs[i] + " 必须是数字，收到的是：" + server.arg(numericArgs[i]));
                return;
            }
            if (i >= 2 && server.hasArg(numericArgs[i]) && server.arg(numericArgs[i]).indexOf('.') >= 0) {
                server.send(400, "text/plain; charset=utf-8", "运行时长和模式必须是整数，不允许静默截断"); return;
            }
        }
    }

    if (server.hasArg("targetMin")) {
        String value = server.arg("targetMin");
        nextMin = value.toFloat();
        if (value.length() == 0 || !validFloat(nextMin) || nextMin < -40.0 || nextMin > 80.0) {
            server.send(400, "text/plain; charset=utf-8", "目标下限必须在 -40 至 80°C 之间");
            return;
        }
    }
    if (server.hasArg("targetMax")) {
        String value = server.arg("targetMax");
        nextMax = value.toFloat();
        if (value.length() == 0 || !validFloat(nextMax) || nextMax < -40.0 || nextMax > 80.0) {
            server.send(400, "text/plain; charset=utf-8", "目标上限必须在 -40 至 80°C 之间");
            return;
        }
    }
    if (nextMin >= nextMax) {
        server.send(400, "text/plain; charset=utf-8", "目标下限必须小于目标上限");
        return;
    }

    if (server.hasArg("waterDur")) {
        String value = server.arg("waterDur");
        nextWaterDuration = value.toInt();
        if (value.length() == 0 || nextWaterDuration < 1 || nextWaterDuration > 30) {
            server.send(400, "text/plain; charset=utf-8", "水帘时长必须在 1 至 30 分钟之间");
            return;
        }
    }
    if (server.hasArg("waterDry")) {
        String value = server.arg("waterDry");
        nextWaterDry = value.toInt();
        if (value.length() == 0 || nextWaterDry < 1 || nextWaterDry > 1440) {
            server.send(400, "text/plain; charset=utf-8", "水帘补湿间隔必须在 1 至 1440 分钟之间");
            return;
        }
    }
    if (server.hasArg("minRun")) {
        String value = server.arg("minRun");
        nextMinRun = value.toInt();
        if (value.length() == 0 || nextMinRun < 1 || nextMinRun > 1440) {
            server.send(400, "text/plain; charset=utf-8", "排风扇最小运行时间必须在 1 至 1440 分钟之间（建议 5 分钟以上，过短会导致频繁启停）");
            return;
        }
    }
    if (server.hasArg("wdtMode")) {
        nextWatchdogMode = server.arg("wdtMode").toInt();
        if (nextWatchdogMode < 0 || nextWatchdogMode > 1) {
            server.send(400, "text/plain; charset=utf-8", "失联看护模式无效");
            return;
        }
    }
    if (server.hasArg("fanMode")) {
        nextFanMode = server.arg("fanMode").toInt();
        if (nextFanMode < 0 || nextFanMode > 1) {
            server.send(400, "text/plain; charset=utf-8", "排风扇运行模式无效");
            return;
        }
    }
    if (server.hasArg("fanHold")) {
        String value = server.arg("fanHold");
        nextFanHold = value.toInt();
        if (value.length() == 0 || nextFanHold < 1 || nextFanHold > 1440) {
            server.send(400, "text/plain; charset=utf-8", "连续运行最短时长必须在 1 至 1440 分钟之间（建议 15 分钟以上）");
            return;
        }
    }
    if (server.hasArg("fanRelM")) {
        String value = server.arg("fanRelM");
        nextFanRelM = value.toInt();
        if (value.length() == 0 || nextFanRelM < 0 || nextFanRelM > 20) {
            server.send(400, "text/plain; charset=utf-8", "停机迟滞必须为 0 至 20°C");
            return;
        }
    }
    if (server.hasArg("fanMaxH")) {
        String value = server.arg("fanMaxH");
        nextFanMaxH = value.toInt();
        if (value.length() == 0 || nextFanMaxH < 1 || nextFanMaxH > 1440) {
            server.send(400, "text/plain; charset=utf-8",
                "定时休息的连续运行时长必须在1至1440分钟之间");
            return;
        }
    }
    if (server.hasArg("fullConfig") || server.hasArg("fanRestEnable")) nextRestEnabled = server.arg("fanRestEnable") == "1";
    if (server.hasArg("fanRestMin")) {
        nextRestMin = server.arg("fanRestMin").toInt();
        if (nextRestMin < 1 || nextRestMin > 1440) { server.send(400, "text/plain; charset=utf-8", "休息时长必须在1至1440分钟之间"); return; }
    }

    // 水帘日程：勾选框未勾选时浏览器不发该参数，所以用 hasArg 判断而不是取值
    if (server.hasArg("fullConfig") || server.hasArg("wtEnable")) nextWtEnable = server.arg("wtEnable") == "1";
    if (server.hasArg("wtFrom")) {
        nextWtFrom = server.arg("wtFrom");
        nextWtFrom.trim();
        if (nextWtFrom.length() > 0 && parseDateKey(nextWtFrom) == 0) {
            server.send(400, "text/plain; charset=utf-8", "启用起始日期格式无效，应为 YYYY-MM-DD");
            return;
        }
    }
    if (server.hasArg("wtTo")) {
        nextWtTo = server.arg("wtTo");
        nextWtTo.trim();
        if (nextWtTo.length() > 0 && parseDateKey(nextWtTo) == 0) {
            server.send(400, "text/plain; charset=utf-8", "启用结束日期格式无效，应为 YYYY-MM-DD");
            return;
        }
    }
    long nextFromKey = parseDateKey(nextWtFrom);
    long nextToKey = parseDateKey(nextWtTo);
    if (nextFromKey != 0 && nextToKey != 0 && nextFromKey > nextToKey) {
        server.send(400, "text/plain; charset=utf-8", "启用起始日期不能晚于结束日期");
        return;
    }

    guard.lock();
    if (rebootRequested || !controlTaskReady) { guard.unlock(); server.send(503, "text/plain; charset=utf-8", "控制未就绪或正在重启，未应用设置"); return; }
    if (configRevision != originalRevision) { guard.unlock(); server.send(409, "text/plain; charset=utf-8", "设备状态已变化，请刷新后重试"); return; }
    ConfigRecord before = captureConfig();
    targetTempMin = nextMin;
    targetTempMax = nextMax;
    waterDurationMin = nextWaterDuration;
    waterDryIntervalMin = nextWaterDry;
    minRunTimeMin = nextMinRun;
    watchdogMode = nextWatchdogMode;
    fanMode = nextFanMode;
    fanHoldTimeMin = nextFanHold;
    fanReleaseMargin = nextFanRelM;
    fanMaxHoldMin = nextFanMaxH;
    fanRestEnabled = nextRestEnabled; fanRestMinutes = nextRestMin;
    waterCurtainEnabled = nextWtEnable;
    waterEnableFrom = nextWtFrom;
    waterEnableTo = nextWtTo;
    sanitizeConfig();

    if (!saveConfig()) {
        applyConfig(before);
        guard.unlock();
        server.send(500, "text/plain; charset=utf-8", "NVS保存或读回核验失败，未应用设置；请刷新确认状态，重启后配置可能不同"); return;
    }
    configRevision++;

    Serial.printf("配置已更新: 目标%.1f-%.1f 水帘润湿%d分/间隔%d分 最小运行%d分 手动F%d/W%d 看护%d 风机模式%d(连开%d分/迟滞%.1f°C)\n",
        targetTempMin, targetTempMax, waterDurationMin, waterDryIntervalMin, minRunTimeMin,
        fanManual, waterManual, watchdogMode,
        fanMode, fanHoldTimeMin, (float)fanReleaseMargin);
    Serial.printf("水帘日程: 总开关%s 启用日期%s ~ %s\n",
        waterCurtainEnabled ? "开" : "关",
        waterEnableFrom.length() ? waterEnableFrom.c_str() : "不限",
        waterEnableTo.length() ? waterEnableTo.c_str() : "不限");

    runLocalControl();
    uint32_t appliedRevision = configRevision;
    guard.unlock();
    if (server.arg("ajax") == "1") {
        server.send(200, "application/json", "{\"ok\":true,\"configRevision\":" + String(appliedRevision) + "}");
    } else {
        server.sendHeader("Location", "/");
        server.send(303);
    }
}

// 独立解锁不意味着开启，也不隐式回自动。先强制关水，再核验锁状态落盘。
void handleWaterUnlock() {
    StateGuard guard;
    if (rebootRequested || !controlTaskReady) { guard.unlock(); server.send(503, "text/plain; charset=utf-8", "控制未就绪或正在重启"); return; }
    if (!watchdogWaterForceClosed) { guard.unlock(); server.send(409, "text/plain; charset=utf-8", "水帘当前未锁定，无需解锁；未改变工作档位"); return; }
    stopWater(millis()); waterManual = 2; waterManualAt = millis(); waterUnlockHold = true;
    watchdogWaterForceClosed = false;
    bool ok = persistWaterLock();
    if (!ok) {
        watchdogWaterForceClosed = true; waterLockDirty = true;
    }
    stateRevision++;
    controlRelays();
    guard.unlock();
    if (!ok) { server.send(500, "text/plain; charset=utf-8", "解锁持久化失败，水帘仍保持锁定和关闭，请检查NVS"); return; }
    server.send(200, "application/json", "{\"ok\":true,\"waterOff\":true}");
}

// ==================== 初始化 ====================

// 任务看门狗：主循环卡死（Flash/网络/库阻塞）时复位，避免继电器停在最后状态。
// 复位后 setup() 会先把两个继电器置为断开；但继电器模块的保持电流来自 5V，
// 软件复位不能代替硬件过温/过流/急停保护，也不保证模块在复位瞬间一定释放。
void setupWatchdog() {
    esp_task_wdt_config_t config = {};
    config.timeout_ms = 30000;
    config.idle_core_mask = 0;
    config.trigger_panic = true;
    esp_err_t err = esp_task_wdt_init(&config);
    if (err == ESP_ERR_INVALID_STATE) {
        // Arduino 核心可能已经初始化过 TWDT，改配置而不是重复初始化。
        err = esp_task_wdt_reconfigure(&config);
    }
    if (err != ESP_OK) {
        Serial.printf("任务看门狗配置失败: %d（温控继续，但主循环卡死无法自动复位）\n", (int)err);
        return;
    }
    esp_err_t added = esp_task_wdt_add(NULL);
    Serial.println(added == ESP_OK ? "任务看门狗已启用: 30 秒" : "任务看门狗订阅主循环失败");
}

void setup() {
    Serial.begin(115200);
    // HardwareSerial日志可能等待TX；不使用不存在的发送超时API。

    // setup阶段预置关闭电平、切输出后再次写关闭。
    // 不能据此保证ROM/bootloader/复位高阻阶段电平；须有外部默认断开的兼容3.3V驱动。
    // GPIO14兼有JTAG功能，不承诺启动无脉冲；需在实际模块上用示波器核验。
    digitalWrite(RELAY_FAN, relayLevel(false));
    digitalWrite(RELAY_WATER, relayLevel(false));
    pinMode(RELAY_FAN, OUTPUT);
    pinMode(RELAY_WATER, OUTPUT);
    digitalWrite(RELAY_FAN, relayLevel(false));
    digitalWrite(RELAY_WATER, relayLevel(false));

    initLocalTimeZone(); // 不依赖WiFi，先于任何日期门控
    setupWatchdog();
    stateMutex = xSemaphoreCreateMutex();
    loadConfig();
    sensorRxQueue = xQueueCreate(16, sizeof(ReceivedSample));
    if (!sensorRxQueue) Serial.println("测温接收队列创建失败；将显示无数据并进入失联看护，请检查内存");
    setupWiFi();
    setupESPNow();
    setupWebServer();
    bool taskCreated = false;
    if (stateMutex) {
        // 控制优先级2，高于HTTP loop的1；控制任务独立订阅WDT，不能由网页任务代喂。
        taskCreated = xTaskCreate(controlTask, "temperature-control", 6144, nullptr, 2, nullptr) == pdPASS;
    }
    if (!taskCreated) Serial.println("控制任务创建失败：输出保持断开，网页仅供查看/换网/重启，禁止输出控制，请检查内存");
    Serial.println("============ 控制节点启动完成 ============");
    // 开机打印实际生效的继电器配置。烧录后对照接线看一眼就能确认"烧进去的版本"
    // 和"手上的线"是不是一回事 —— 引脚或极性对不上，继电器就会完全不受控。
    Serial.printf("继电器: 排风扇 D%d, 水帘 D%d, %s, 上电默认%s\n",
                  RELAY_FAN, RELAY_WATER,
                  RELAY_ACTIVE_LOW ? "低电平触发(跳线L)" : "高电平触发(跳线H)",
                  relayLevel(false) == HIGH ? "高电平(断开)" : "低电平(断开)");
    if (WiFi.status() == WL_CONNECTED) {
        Serial.print("访问网站: http://"); Serial.println(WiFi.localIP());
    } else if (networkPortal.fallbackActive()) Serial.println("路由器未连接，备用热点已启动，可访问 http://192.168.4.1/");
    else Serial.println("路由器尚未连上；连接失败后将尝试备用热点，实际状态见/wifi或启动日志");
    Serial.print("MAC: ");
    Serial.println(WiFi.macAddress());
}

// ==================== 主循环 ====================

void controlTask(void*) {
    { StateGuard guard; controlTaskReady = true; }
    if (esp_task_wdt_add(NULL) != ESP_OK) Serial.println("控制任务WDT订阅失败，请检查系统配置");
    for (;;) {
        esp_task_wdt_reset();
        {
            StateGuard guard;
            receiveSensorSamples();
            runLocalControl();
#if INCLUDE_uxTaskGetStackHighWaterMark
            if ((unsigned long)(millis() - lastStackCheckAt) >= 5000) {
                lastStackCheckAt = millis();
                uint32_t freeStack = (uint32_t)uxTaskGetStackHighWaterMark(nullptr); // ESP-IDF单位为字节
                if (controlStackMinBytes == 0 || freeStack < controlStackMinBytes) controlStackMinBytes = freeStack;
            }
#endif
            unsigned long now = millis();
            if ((unsigned long)(now - lastDebugPrintAt) >= 30000) {
                lastDebugPrintAt = now;
                Serial.printf("温度:%.4f 风扇:%d 水帘:%d 超时:%d 丢包:%lu RX队列丢弃:%lu\n",
                    currentTemp, fanOn, waterOn, dataTimeout,
                    (unsigned long)sensorMissingTotal, (unsigned long)sensorRxDropped);
            }
        }
        serviceReboot(); // HTTP响应缓慢时仍可由独立控制任务处理重启
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void loop() {
    esp_task_wdt_reset();
    serviceReboot(); // 控制任务创建失败时的重启兜底
    maintainESPNow((uint32_t)millis());
    maintainWiFi();
    server.handleClient(); // 独立任务继续控制；长时间HTTP阻塞仍可能触发loop任务看门狗复位，需实机压测
    serviceReboot();
    delay(5);
}
