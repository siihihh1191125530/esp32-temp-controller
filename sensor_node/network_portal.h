#pragma once
// Arduino-ESP32 3.x。设备独立配网，不依赖电脑服务；只在主循环调用。
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WebServer.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_random.h>
#include <esp_wifi.h>
#include <string.h>

// Finesse UI product规范：统一色彩、排版、导航与组件；全部内嵌，不依赖CDN。
constexpr size_t DEVICE_UI_PAGE_CAP = 34000;
inline bool deviceUiAppend(String& out, const char* value) {
    size_t before = out.length(), count = strlen(value);
    return before + count <= DEVICE_UI_PAGE_CAP && out.concat(value) && out.length() == before + count;
}
inline bool deviceUiAppend(String& out, const String& value) {
    size_t before = out.length(), count = value.length();
    return before + count <= DEVICE_UI_PAGE_CAP && out.concat(value) && out.length() == before + count;
}
inline bool deviceUiReplace(String& out, const String& from, const String& to, bool allowEmpty = false) {
    if (!from.length() || (!allowEmpty && !to.length())) return false;
    size_t count = 0; int pos = 0;
    while ((pos = out.indexOf(from, pos)) >= 0) { count++; pos += from.length(); }
    if (!count) return false;
    long expected = (long)out.length() + (long)count * ((long)to.length() - (long)from.length());
    if (expected < 0 || expected > (long)DEVICE_UI_PAGE_CAP) return false;
    out.replace(from, to);
    return out.length() == (size_t)expected && out.indexOf(from) < 0;
}
inline bool deviceUiComplete(const String& out) {
    const char* end = "</body></html>";
    return out.length() >= 1000 && out.indexOf("<!doctype html>") == 0 &&
           out.indexOf("<main") >= 0 && out.indexOf("</main>") >= 0 &&
           out.indexOf(end) == (int)out.length() - (int)strlen(end);
}
inline const char* deviceUiStyle() { return R"UICSS(/* finesse · product / equipment console · cool-slate + indigo · restrained, offline-first */
:root{color-scheme:light;--page:#eceff3;--bg:#f9fafc;--panel-2:#f1f3f7;--ink-1:#23272f;--ink-2:#454e5e;--ink-3:#566175;--accent:#5142b8;--accent-hover:#43349d;--accent-soft:#ece9fb;--accent-line:#cbc4f0;--on-accent:#faf9ff;--up:#1d6b50;--up-soft:#e6f2ea;--down:#a03946;--down-soft:#f8e9ec;--warn:#875a15;--warn-soft:#fbf1db;--border:rgba(35,39,47,.10);--field-border:#858fa1;--shadow:0 2px 4px rgba(35,39,47,.035),0 10px 24px rgba(35,39,47,.025);--shadow-lg:0 12px 32px rgba(35,39,47,.10);--r:20px;--r-sm:12px;--font:system-ui,-apple-system,"Segoe UI","Microsoft YaHei",sans-serif;--numeric:"Bahnschrift","DIN Alternate",var(--font);--bar-h:78px;font-family:var(--font);font-size:14px;color:var(--ink-1);background:var(--page)}
*{box-sizing:border-box}html,body{margin:0;overflow-x:clip;scroll-padding-top:calc(var(--bar-h) + 18px)}body{min-width:0;line-height:1.6}h1,h2,h3,p{margin:0}h1,h2{min-width:0;overflow-wrap:anywhere}h1{font-size:28px;line-height:1.35;font-weight:700;letter-spacing:-.035em}h2{font-size:17px;font-weight:650;letter-spacing:-.02em}h3{font-size:16px;font-weight:650}a{color:var(--accent);text-decoration:none}a,button,input,select,summary{-webkit-tap-highlight-color:transparent}button,input,select{font:inherit}button,a.button{display:inline-flex;align-items:center;justify-content:center;gap:8px;min-height:44px;padding:10px 17px;border:1px solid transparent;border-radius:var(--r-sm);background:var(--accent);color:var(--on-accent);font-size:14px;font-weight:600;line-height:1.35;white-space:nowrap;cursor:pointer;transition:background .15s ease,box-shadow .15s ease,transform .15s ease}button:hover:not(:disabled),a.button:hover{background:var(--accent-hover)}button:active:not(:disabled),a.button:active{transform:translateY(1px)}button.secondary,a.button.secondary{background:var(--bg);border-color:var(--border);color:var(--ink-2)}button.secondary:hover:not(:disabled),a.button.secondary:hover{background:var(--panel-2);border-color:var(--field-border)}button.danger{background:var(--down-soft);color:var(--down);border-color:var(--down)}button.danger:hover:not(:disabled){background:var(--down);color:var(--on-accent)}button:disabled{opacity:.5;cursor:not-allowed;transform:none}a:focus-visible,button:focus-visible,input:focus-visible,select:focus-visible,summary:focus-visible{outline:2px solid var(--accent);outline-offset:3px}.skip{position:fixed;z-index:100;left:16px;top:-80px;padding:12px 18px;background:var(--accent);color:var(--on-accent);border-radius:var(--r-sm)}.skip:focus{top:12px}
.appbar{position:sticky;top:0;z-index:30;background:var(--bg);border-bottom:1px solid var(--border)}.bar-inner{max-width:1184px;min-height:var(--bar-h);padding:12px 28px;margin:auto;display:grid;grid-template-columns:minmax(0,1fr) auto minmax(0,1fr);align-items:center;gap:20px}.brand{display:inline-flex;align-items:center;gap:11px;width:max-content;color:var(--ink-1)}.brand-mark{width:36px;height:36px;border-radius:11px;display:grid;place-items:center;background:var(--ink-1);color:var(--on-accent)}.brand-mark svg{width:21px;height:21px}.brand strong{display:block;font-size:15px;line-height:1.35;font-weight:700;letter-spacing:-.02em}.brand small{display:block;font-size:11px;color:var(--ink-3);line-height:1.5;letter-spacing:.02em}.nav{display:flex;gap:4px;padding:4px;background:var(--panel-2);border-radius:12px}.nav a{min-height:44px;display:inline-flex;align-items:center;justify-content:center;padding:8px 16px;border-radius:9px;color:var(--ink-2);font-size:13px;font-weight:550;white-space:nowrap}.nav a:hover{color:var(--accent);background:var(--accent-soft)}.nav a[aria-current=page]{background:var(--bg);color:var(--accent);box-shadow:0 1px 4px var(--border);font-weight:650}.header-meta{display:flex;justify-content:flex-end;min-width:0}.badge{display:inline-flex;align-items:center;gap:7px;padding:6px 10px;border-radius:999px;background:var(--panel-2);color:var(--ink-3);font-size:12px;font-weight:550;white-space:nowrap}.badge::before{content:"";width:6px;height:6px;border-radius:50%;background:currentColor;flex:none}.badge[data-state=online]{background:var(--up-soft);color:var(--up)}.badge[data-state=offline],.badge[data-state=restarting]{background:var(--warn-soft);color:var(--warn)}
main{width:100%;max-width:1184px;margin:auto;padding:32px 28px 24px}.page-heading{display:flex;align-items:flex-end;justify-content:space-between;gap:20px;margin-bottom:24px}.eyebrow{display:block;margin-bottom:8px;color:var(--ink-3);font-size:12px;font-weight:550;letter-spacing:.04em}.subtitle{color:var(--ink-3);font-size:13px;line-height:1.8;margin-top:8px}.quiet-meta{color:var(--ink-3);font-size:12px;white-space:nowrap}.panel{min-width:0;background:var(--bg);border:1px solid var(--border);border-radius:var(--r);box-shadow:var(--shadow)}.section-top{display:flex;align-items:center;justify-content:space-between;gap:12px;margin-bottom:16px}.section-top p{font-size:12px;color:var(--ink-3)}.status-line{display:flex;justify-content:space-between;align-items:center;gap:12px;margin:16px 0 22px;color:var(--ink-3);font-size:12px}.status-line .update{font-variant-numeric:tabular-nums;overflow-wrap:anywhere}.live-grid{display:grid;grid-template-columns:minmax(0,1.1fr) repeat(2,minmax(0,1fr));gap:16px;align-items:stretch}.reading,.device-card{padding:24px;min-width:0}.reading{background:var(--accent-soft);border-color:var(--accent-line);display:flex;flex-direction:column}.reading-title{display:flex;align-items:center;justify-content:space-between;color:var(--accent);font-size:13px;font-weight:600}.glyph{width:36px;height:36px;display:grid;place-items:center;border-radius:11px;background:var(--panel-2);color:var(--ink-2);flex:none}.glyph svg{width:20px;height:20px;fill:none;stroke:currentColor;stroke-width:1.6;stroke-linecap:round;stroke-linejoin:round}.reading .glyph{background:var(--bg);color:var(--accent)}#temp{display:block;font-family:var(--numeric);font-weight:600;font-size:52px;letter-spacing:-.045em;line-height:1.25;font-variant-numeric:tabular-nums;margin:28px 0 5px;white-space:nowrap}.reading-caption{font-size:12px;color:var(--ink-3);margin-bottom:24px}.range-box{border-top:1px solid var(--accent-line);padding-top:15px;margin-top:auto}.range-box span{display:block;font-size:12px;color:var(--ink-3)}#range{display:block;font-size:17px;font-family:var(--numeric);font-weight:550;font-variant-numeric:tabular-nums;overflow-wrap:anywhere;margin-top:5px}.device-card{display:flex;flex-direction:column}.device-title{display:flex;align-items:center;justify-content:space-between;gap:10px}.device-name{display:flex;align-items:center;gap:11px}.mode-label{color:var(--ink-3);font-size:12px;padding:4px 8px;background:var(--panel-2);border-radius:7px;white-space:nowrap}.output-label{font-size:11px;color:var(--ink-3);margin:24px 0 5px}.output{font-size:25px;font-weight:650;letter-spacing:-.035em;line-height:1.4}.output[data-state=on]{color:var(--up)}.output[data-state=off]{color:var(--ink-2)}.timer{font-size:12px;line-height:1.8;color:var(--ink-3);min-height:44px;margin:8px 0 20px;font-variant-numeric:tabular-nums;overflow-wrap:anywhere}.actions{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:3px;padding:4px;background:var(--panel-2);border-radius:13px;margin-top:auto}.actions button{padding:8px 4px;background:transparent;color:var(--ink-2);border-radius:9px;min-width:0;font-size:13px}.actions button:hover:not(:disabled){background:var(--accent-soft);color:var(--accent)}.actions button[aria-pressed=true]{background:var(--bg);color:var(--accent);box-shadow:0 1px 5px var(--border)}#water-unlock{width:100%;margin-top:10px;min-height:44px;font-size:12px}.control-note{min-height:44px;margin-top:10px;display:flex;align-items:center;justify-content:center;color:var(--ink-3);font-size:12px}.safety-strip{display:flex;align-items:flex-start;justify-content:space-between;gap:16px;margin:16px 0 28px;padding:14px 18px;border:1px solid var(--border);border-radius:var(--r-sm);color:var(--ink-3);font-size:12px}.safety-strip strong{color:var(--ink-2);font-weight:600}.safety-strip summary{color:var(--accent);cursor:pointer;white-space:nowrap;min-height:24px}.safety-strip details{max-width:54%}.safety-strip details p{margin-top:10px;line-height:1.9}.alert{padding:14px 17px;border-radius:var(--r-sm);border:1px solid var(--warn);background:var(--warn-soft);color:var(--warn);font-size:13px;line-height:1.8;margin-bottom:16px;overflow-wrap:anywhere}.alert[hidden]{display:none}#message{padding:15px 18px;margin:18px 0;border:1px solid var(--up);border-radius:var(--r-sm);background:var(--up-soft);color:var(--up);font-size:13px;white-space:pre-line;overflow-wrap:anywhere}#message:empty{display:none}#message.bad{color:var(--down);background:var(--down-soft);border-color:var(--down)}#live.stale .reading,#live.stale .output{opacity:.55}.link-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px}.link-card{display:flex;gap:16px;padding:22px}.link-card .link-copy{flex:1;min-width:0}.link-card p{font-size:13px;color:var(--ink-3);margin:6px 0 16px;line-height:1.8}.text-link{display:inline-flex;align-items:center;gap:8px;min-height:44px;color:var(--accent);font-size:13px;font-weight:600;white-space:nowrap}.text-link::after{content:"→";font-size:18px;font-weight:400}.maintenance{display:flex;align-items:center;justify-content:space-between;gap:20px;padding:20px 24px;margin-top:18px}.maintenance p{color:var(--ink-3);font-size:12px;margin-top:4px;max-width:720px}.footer{max-width:1184px;margin:0 auto;padding:0 28px 28px;color:var(--ink-3);font-size:11px;display:flex;justify-content:space-between;gap:14px;line-height:1.8}.footer a{white-space:nowrap}
)UICSS"; }
inline const char* deviceUiFormStyle() { return R"UICSS(.settings-layout{display:grid;grid-template-columns:minmax(0,1fr) 272px;gap:22px;align-items:start}.settings-form{min-width:0}.settings-panel{padding:24px;margin-bottom:18px;scroll-margin-top:calc(var(--bar-h) + 16px)}.numbered-heading{display:flex;align-items:center;gap:12px;margin-bottom:22px}.section-number{font-family:var(--numeric);font-size:12px;color:var(--accent);background:var(--accent-soft);border:1px solid var(--accent-line);border-radius:10px;width:32px;height:32px;display:grid;place-items:center;flex:none}.section-note{color:var(--ink-3);font-size:12px;margin-top:3px}.field-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:20px 18px}.field{min-width:0}.field.full{grid-column:1/-1}.field label{display:block;color:var(--ink-2);font-size:13px;font-weight:600;margin-bottom:8px}.field input:not([type=checkbox]),.field select{display:block;width:100%;min-width:0;min-height:46px;padding:11px 12px;border:1px solid var(--field-border);border-radius:10px;background:var(--bg);color:var(--ink-1);font-size:16px;line-height:1.4;font-variant-numeric:tabular-nums}.field input:disabled{background:var(--panel-2);color:var(--ink-3);border-color:var(--border)}.field input:focus,.field select:focus{border-color:var(--accent)}.hint{font-size:12px;line-height:1.8;color:var(--ink-3);margin-top:7px;overflow-wrap:anywhere}.inline-note{padding:12px 14px;margin-top:20px;border-radius:10px;background:var(--panel-2);color:var(--ink-3);font-size:12px;line-height:1.8}.inline-note.warning{background:var(--warn-soft);color:var(--warn)}.check-row{display:flex;align-items:center;gap:12px;padding:14px 16px;border:1px solid var(--border);border-radius:var(--r-sm);background:var(--panel-2);min-height:60px;cursor:pointer}.check-row input{width:20px;height:20px;accent-color:var(--accent);flex:none;margin:0}.check-row strong{display:block;font-weight:600;font-size:13px}.check-row small{display:block;color:var(--ink-3);font-size:12px;margin-top:2px}.aside{position:sticky;top:calc(var(--bar-h) + 22px);min-width:0}.aside .panel{padding:20px;margin-bottom:16px}.aside h2{font-size:14px;margin-bottom:16px}.preview-list{margin:0}.preview-list>div{padding:12px 0;border-bottom:1px solid var(--border)}.preview-list>div:first-child{padding-top:0}.preview-list>div:last-child{border-bottom:0}.preview-list dt{color:var(--ink-3);font-size:12px;margin-bottom:5px}.preview-list dd{margin:0;color:var(--ink-1);font-size:13px;font-weight:550;overflow-wrap:anywhere;font-variant-numeric:tabular-nums}.aside-links{display:grid;gap:4px}.aside-links a{color:var(--ink-2);padding:9px 0;font-size:12px;min-height:44px}.aside-links a:hover{color:var(--accent)}.commit-bar{position:sticky;bottom:max(14px,env(safe-area-inset-bottom));z-index:20;background:var(--bg);border:1px solid var(--border);border-radius:16px;box-shadow:var(--shadow-lg);padding:14px 18px;margin-top:12px;display:flex;align-items:center;justify-content:space-between;gap:14px;flex-wrap:wrap}.commit-bar .commit-note{font-size:12px;color:var(--ink-3)}#save-result{width:100%;font-size:13px;line-height:1.8;white-space:pre-wrap;overflow-wrap:anywhere}#save-result:empty{display:none}#save-result.good{color:var(--up)}#save-result.bad{color:var(--down)}.network-layout{display:grid;grid-template-columns:minmax(0,1fr) 320px;gap:22px;align-items:start}.network-form{padding:26px}.network-form .field+.field{margin-top:22px}.network-form .check-row{margin-top:22px}.network-form .commit-bar{position:static;margin-top:22px;padding:0;box-shadow:none;border:0;justify-content:flex-start}.network-form #wifi-message:empty{display:none}#wifi-message{font-size:13px;line-height:1.8;color:var(--accent);margin-top:16px;overflow-wrap:anywhere}.network-status{padding:24px}.network-status h2{margin-bottom:18px}.network-status .preview-list dd{font-family:var(--font);font-weight:500}.network-status .status-copy{font-size:12px;color:var(--ink-3);margin-top:18px}.steps{padding-left:18px;margin:8px 0 0;color:var(--ink-3);font-size:12px;line-height:1.9}.steps li+li{margin-top:8px}.network-result{max-width:700px;margin:30px auto;padding:28px}.network-result h1{font-size:24px}.network-result p{font-size:14px;line-height:1.9;color:var(--ink-2);margin:16px 0}.network-result .text-link{margin-right:18px}
)UICSS"; }
inline const char* deviceUiResponsiveStyle() { return R"UICSS(@media(min-width:1200px){.reading,.device-card{min-height:316px}}@media(max-width:980px){.settings-layout,.network-layout{grid-template-columns:minmax(0,1fr)}.aside{position:static;display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:16px}.aside .panel{margin:0}.live-grid{grid-template-columns:repeat(2,minmax(0,1fr))}.reading{grid-column:1/-1;display:grid;grid-template-columns:1fr 1fr;gap:0 28px}.reading-title{grid-column:1/-1}#temp{margin-top:18px}.reading-caption{margin-bottom:0}.range-box{grid-column:2;grid-row:2/4;margin-top:18px;padding:12px 0 12px 24px;border-top:0;border-left:1px solid var(--accent-line);align-self:center}.bar-inner{gap:14px}.nav a{padding:8px 12px}}@media(max-width:680px){:root{--bar-h:116px}.bar-inner{grid-template-columns:minmax(0,1fr) auto;padding:12px 16px 10px;gap:10px}.brand-mark{width:32px;height:32px}.brand strong{font-size:14px}.nav{grid-column:1/-1;grid-row:2;justify-content:stretch}.nav a{flex:1;min-height:44px;font-size:13px;padding:8px 10px}.header-meta{grid-column:2;grid-row:1}.badge{font-size:11px;padding:6px 9px}main{padding:24px 16px 20px}.page-heading{align-items:flex-start;gap:14px;margin-bottom:20px}h1{font-size:24px}.quiet-meta{display:none}.subtitle{font-size:12px}.live-grid,.link-grid{grid-template-columns:minmax(0,1fr);gap:14px}.reading,.device-card{padding:20px}.reading{grid-column:auto;grid-template-columns:minmax(0,1fr)}#temp{font-size:50px;margin:18px 0 3px}.range-box{grid-column:auto;grid-row:auto;border-left:0;border-top:1px solid var(--accent-line);padding:13px 0 0;margin-top:16px}.reading-caption{display:none}.output-label{margin-top:18px}.output{font-size:23px}.timer{min-height:0;margin-bottom:18px}.actions{margin-top:0}.actions button{font-size:14px}.status-line{margin:14px 0 18px}.safety-strip{flex-direction:column;gap:10px;padding:14px;margin:14px 0 24px}.safety-strip details{max-width:none;width:100%}.safety-strip summary{min-height:44px;padding:10px 0}.link-card{padding:20px}.maintenance{padding:20px;align-items:flex-start;flex-direction:column}.maintenance button{width:100%}.footer{padding:0 16px 24px;flex-direction:column;gap:4px}.settings-panel{padding:20px;margin-bottom:14px}.field-grid{gap:20px 14px}.field-grid .field.full{grid-column:1/-1}.field label{font-size:13px}.numbered-heading{margin-bottom:20px}.aside{display:block}.aside .panel{margin:16px 0 0}.aside-links{grid-template-columns:repeat(2,minmax(0,1fr))}.commit-bar{padding:12px 14px;bottom:max(10px,env(safe-area-inset-bottom))}.commit-bar .commit-note{font-size:11px}.commit-bar button{padding:11px 16px}.network-form,.network-status{padding:20px}.network-layout{gap:16px}.network-form .commit-bar{flex-direction:column;align-items:stretch}.network-result{margin:0;padding:22px}.network-result h1{font-size:23px}}@media(max-width:374px){.field-grid{grid-template-columns:minmax(0,1fr)}.brand small{font-size:10px}.badge{font-size:10px}main{padding-left:12px;padding-right:12px}.device-card,.reading,.settings-panel,.network-form,.network-status{padding:18px}.commit-bar .commit-note{max-width:135px}.nav a{padding:8px 5px}.section-top p{display:none}}@media(prefers-reduced-motion:reduce){*,*::before,*::after{scroll-behavior:auto!important;transition:none!important;animation:none!important}}
)UICSS"; }
inline String deviceUiHeader(const char* current, bool sensor = false) {
    String header = R"UI(<a class="skip" href="#main">跳到主要内容</a><header class="appbar"><div class="bar-inner"><a class="brand" href="/"><span class="brand-mark" aria-hidden="true"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.6" stroke-linecap="round" stroke-linejoin="round"><path d="M9 14.8V5a3 3 0 0 1 6 0v9.8a5 5 0 1 1-6 0Z"/><path d="M12 8v10"/></svg></span><span><strong>温控系统</strong><small>)UI";
    header += sensor ? "检测节点 · 设备直连" : "控制节点 · 设备直连";
    header += "</small></span></a><nav class=\"nav\" aria-label=\"主要导航\">";
    if (!sensor) {
        header += String("<a href=\"/\"") + (strcmp(current, "live") == 0 ? " aria-current=\"page\"" : "") + ">实时控制</a>";
        header += String("<a href=\"/config\"") + (strcmp(current, "config") == 0 ? " aria-current=\"page\"" : "") + ">温控参数</a>";
    }
    header += String("<a href=\"/wifi\"") + (strcmp(current, "wifi") == 0 ? " aria-current=\"page\"" : "") + ">网络设置</a></nav><div class=\"header-meta\">";
    header += strcmp(current, "live") == 0 ? "<span class=\"badge\" id=\"connection\" role=\"status\">正在连接…</span>" : "<span class=\"badge\">本机直连</span>";
    header += "</div></div></header>";
    return header;
}
inline String deviceUiStart(const char* title, const char* current, bool sensor = false) {
    String page;
    if (!page.reserve(DEVICE_UI_PAGE_CAP)) return String();
    page = "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1,viewport-fit=cover\"><meta name=\"color-scheme\" content=\"light\"><title>";
    String header = deviceUiHeader(current, sensor);
    if (!header.length() || !deviceUiAppend(page, title) || !deviceUiAppend(page, " · 温控系统</title><style>") ||
        !deviceUiAppend(page, deviceUiStyle()) ||
        (strcmp(current, "live") != 0 && !deviceUiAppend(page, deviceUiFormStyle())) ||
        !deviceUiAppend(page, deviceUiResponsiveStyle()) || !deviceUiAppend(page, "</style></head><body>") || !deviceUiAppend(page, header)) return String();
    return page;
}
inline const char* deviceUiFooter() {
    return "<footer class=\"footer\"><span>本机独立运行 · 无需电脑后台 · 不保存温度历史</span><span>仅用于可信局域网 · 软件不能替代硬件保护</span></footer>";
}

class NetworkPortal {
    struct Profile {
        uint32_t version;
        char ssid[33];
        char password[64];
    } active_ = {}, candidate_ = {};
    // 仅迁移上一版NVS布局，保留WiFi凭据；电脑地址/令牌读取后不再使用。
    struct LegacyProfile {
        uint32_t version; char ssid[33]; char password[64];
        char host[16]; uint16_t port; char token[65];
    };
    static_assert(sizeof(Profile) == 104 && sizeof(LegacyProfile) == 188, "network NVS layout changed");
    static constexpr uint32_t trialTimeoutMs = 90000; // 覆盖两次连接及中间30秒ESP-NOW通信窗口
    static constexpr uint32_t hotspotKeepMs = 5UL * 60UL * 1000UL;
    WebServer& web_;
    const char* role_;
    String csrf_, apName_, message_ = "尚未修改网络";
    String hostname_;
    bool hotspotExpired_ = false;
    bool mdnsReady_ = false, mdnsAttempted_ = false, apCloseAttempted_ = false;
    uint32_t mdnsAttemptAt_ = 0, mdnsIp_ = 0, apCloseAttemptAt_ = 0;
    bool scheduled_ = false, request_ = false, trial_ = false, ap_ = false, connectedSeen_ = false;
    uint32_t scheduledAt_ = 0, trialAt_ = 0, connectedAt_ = 0, ssidCheckedAt_ = 0;
    bool ssidMatches_ = false, ssidCheckDone_ = false;
    bool apAttempted_ = false;
    bool attemptAccepted_ = false, attemptDownSeen_ = false;
    uint32_t apAttemptAt_ = 0;
    void (*changeStartHandler_)(uint32_t) = nullptr;

    static String randomSecret() {
        char value[25];
        snprintf(value, sizeof(value), "%08lx%08lx%08lx", (unsigned long)esp_random(),
                 (unsigned long)esp_random(), (unsigned long)esp_random());
        return String(value);
    }
    static String html(String text) {
        text.replace("&", "&amp;"); text.replace("<", "&lt;"); text.replace(">", "&gt;");
        text.replace("\"", "&quot;"); text.replace("'", "&#39;"); return text;
    }
    static bool printable(const String& text) {
        for (size_t i = 0; i < text.length(); ++i) if (text[i] < 32 || text[i] > 126) return false;
        return true;
    }
    static bool validSsid(const String& text) {
        if (!text.length() || text.length() > 32) return false;
        for (size_t i = 0; i < text.length(); ++i) {
            uint8_t ch = static_cast<uint8_t>(text[i]);
            if (ch < 32 || ch == 127) return false;
        }
        return true;
    }
    void rollback(const char* reason) {
        candidate_ = active_; trial_ = false; request_ = true; connectedSeen_ = false;
        attemptAccepted_ = attemptDownSeen_ = false;
        message_ = reason;
    }

    bool pending() const { return scheduled_ || request_ || trial_; }
    bool hasAddress() const { return WiFi.status() == WL_CONNECTED && uint32_t(WiFi.localIP()) != 0; }
    void maintainMdns(uint32_t now) {
        uint32_t ip = hasAddress() && !pending() ? uint32_t(WiFi.localIP()) : 0;
        if (ip != mdnsIp_) {
            if (mdnsReady_) MDNS.end();
            mdnsReady_ = mdnsAttempted_ = false; mdnsIp_ = ip;
        }
        if (!ip || mdnsReady_ || (mdnsAttempted_ && uint32_t(now - mdnsAttemptAt_) < 30000)) return;
        mdnsAttempted_ = true; mdnsAttemptAt_ = now;
        mdnsReady_ = MDNS.begin(hostname_.c_str());
        if (mdnsReady_ && !MDNS.addService("http", "tcp", 80)) { MDNS.end(); mdnsReady_ = false; }
    }
    String statusPanel() const {
        String out;
        if (!out.reserve(4096)) return String();
        if (!deviceUiAppend(out, String("<section id=\"network-info\" class=\"panel network-status\" data-pending=\"") + (pending() ? "1" : "0") + "\"><h2>设备网络状态</h2><dl class=\"preview-list\"><div><dt>配网结果</dt><dd>" + html(message_) + "</dd></div><div><dt>已保存的 WiFi</dt><dd>" + html(active_.ssid[0] ? active_.ssid : "尚未设置") + "</dd></div>")) return String();
        if (!deviceUiAppend(out, String("<div><dt>路由器连接</dt><dd>") + (hasAddress() ? (pending() ? "已获取地址，正在确认配置" : "已连接") : "尚未获取地址") + "</dd></div><div><dt>局域网访问地址</dt><dd>")) return String();
        if (hasAddress()) {
            String url = "http://" + WiFi.localIP().toString() + "/";
            if (!deviceUiAppend(out, "<a style=\"overflow-wrap:anywhere\" href=\"" + url + "\">" + url + "</a><br><button class=\"secondary\" type=\"button\" data-copy=\"" + url + "\">复制 IP 地址</button>")) return String();
        } else if (!deviceUiAppend(out, "等待连接路由器")) return String();
        String namedUrl = "http://" + hostname_ + ".local/";
        if (!deviceUiAppend(out, "</dd></div><div><dt>固定名称访问</dt><dd><a style=\"overflow-wrap:anywhere\" href=\"" + namedUrl + "\">" + namedUrl + "</a><br><button class=\"secondary\" type=\"button\" data-copy=\"" + namedUrl + "\">复制固定地址</button><br>" + (mdnsReady_ ? "名称服务已启动" : "名称服务待启动，暂请使用 IP 地址") + "</dd></div><div><dt>当前无线信道</dt><dd>" + String(WiFi.channel()) + "</dd></div><div><dt>备用热点</dt><dd>" + html(apName_) + "<br>")) return String();
        uint32_t age = uint32_t(millis() - connectedAt_);
        if (ap_ && connectedSeen_ && !pending()) {
            if (!deviceUiAppend(out, !hotspotExpired_ && age < hotspotKeepMs ? "已开启，约 " + String((hotspotKeepMs - age + 999) / 1000) + " 秒后关闭" : String("正在关闭热点；失败时稍后重试"))) return String();
        } else if (!deviceUiAppend(out, ap_ ? "已开启，联网并保存成功后保留5分钟" : "已关闭或尚未启动")) return String();
        if (!deviceUiAppend(out, "</dd></div></dl><p class=\"status-copy\">请先复制地址，再让手机连接设备所在的 WiFi 后访问。固定名称需要所在网络支持本地发现；打不开时请用 IP 地址。热点关闭前可重新连接设备热点，打开 http://192.168.4.1/wifi 查询。切换信道时可能短暂断开。备用热点为开放网络，无需密码。</p></section>")) return String();
        return out;
    }
    static const char* statusScript() { return R"NETJS(<p id="network-feedback" role="status" style="overflow-wrap:anywhere"></p><script>(()=>{'use strict';
const feedback=document.getElementById('network-feedback');let copying=false;
document.addEventListener('click',async e=>{const button=e.target.closest('[data-copy]');if(!button)return;const value=button.dataset.copy;copying=true;let ok=false;
try{if(navigator.clipboard&&window.isSecureContext){await navigator.clipboard.writeText(value);ok=true;}}catch(_){}
if(!ok){const input=document.createElement('textarea');input.value=value;input.readOnly=true;input.style.position='fixed';input.style.top='0';document.body.appendChild(input);input.select();try{ok=document.execCommand('copy');}catch(_){}input.remove();}
feedback.textContent=ok?'已复制：'+value:'无法自动复制，请长按地址复制：'+value;copying=false;});
async function poll(){if(document.hidden||copying){setTimeout(poll,2000);return;}const abort=new AbortController(),timer=setTimeout(()=>abort.abort(),5000);
try{const response=await fetch('/wifi/status',{cache:'no-store',signal:abort.signal});if(!response.ok)throw Error('status');const text=await response.text();const doc=new DOMParser().parseFromString(text,'text/html'),next=doc.getElementById('network-info');if(!next||!['0','1'].includes(next.dataset.pending))throw Error('format');if(!copying){document.getElementById('network-info').replaceWith(next);document.dispatchEvent(new CustomEvent('network-status',{detail:{pending:next.dataset.pending==='1'}}));}if(feedback.dataset.error==='1'){feedback.textContent='连接已恢复，状态已更新';feedback.dataset.error='0';}}
catch(_){feedback.dataset.error='1';feedback.textContent='暂时无法刷新，以上是最后一次状态。请重新连接设备热点后打开 http://192.168.4.1/wifi；若热点已关闭，请连接原 WiFi 或新 WiFi，使用上方固定地址查询。不要重复提交。';}
finally{clearTimeout(timer);setTimeout(poll,2000);}}setTimeout(poll,1000);
})();</script>)NETJS"; }

    void saveRequest() {
        if (!authorize(true)) return;
        if (scheduled_ || request_ || trial_) { web_.send(409, "text/plain; charset=utf-8", "正在换网，请等待结果后再提交"); return; }
        Profile next; memset(&next, 0, sizeof(next)); next.version = 2; // 包括padding，不携带旧SSID/密码尾部字节
        String ssid = web_.arg("ssid"), password = web_.arg("password");
        if (!validSsid(ssid)) {
            web_.send(400, "text/plain; charset=utf-8", "WiFi名称必须为1~32字节且不能包含控制字符（中文按UTF-8字节计算）"); return;
        }
        if (web_.hasArg("open") && web_.arg("open") != "1") { web_.send(400, "text/plain; charset=utf-8", "开放网络选项无效"); return; }
        bool open = web_.arg("open") == "1";
        if (open) password = "";
        else if (!password.length() && ssid == String(active_.ssid)) password = active_.password;
        if (!open && (password.length() < 8 || password.length() > 63 || !printable(password))) {
            web_.send(400, "text/plain; charset=utf-8", "WiFi密码需8~63位ASCII；同名网络留空保留，开放网络须显式勾选"); return;
        }
        ssid.toCharArray(next.ssid, sizeof(next.ssid));
        password.toCharArray(next.password, sizeof(next.password));
        candidate_ = next; scheduled_ = true; scheduledAt_ = millis();
        attemptAccepted_ = attemptDownSeen_ = connectedSeen_ = false;
        if (changeStartHandler_) changeStartHandler_(scheduledAt_);
        message_ = "正在试连新网络，失败将恢复旧配置；请勿重复提交";
        String response = deviceUiStart("换网请求已接收", "wifi", strcmp(role_, "TempSensor") == 0);
        if (!response.length()) { web_.send(202, "text/plain; charset=utf-8", "换网请求已接收；内存不足未生成页面，请稍后打开/wifi核对结果，勿重复提交"); return; }
        if (!deviceUiAppend(response, "<main id=\"main\"><section class=\"panel network-result\"><h1>配网进度与访问地址</h1><p>请求已接收，正在自动查询结果；连接并保存成功后才会明确提示。试连约90秒失败回退旧配置，请勿重复提交。换网时两板可能短暂失联，控制板换网保护最多90秒，期间不自动喷水。</p>")) { web_.send(202, "text/plain; charset=utf-8", "请求已接收，请打开/wifi核对结果，勿重复提交"); return; }
        String status = statusPanel();
        if (!status.length() || !deviceUiAppend(response, status) || !deviceUiAppend(response, statusScript()) || !deviceUiAppend(response, "<a class=\"text-link\" href=\"/wifi\">网络设置</a><a class=\"text-link\" href=\"/\">返回首页</a></section></main>")) { web_.send(202, "text/plain; charset=utf-8", "请求已接收，请打开/wifi核对结果，勿重复提交"); return; }
        if (!deviceUiAppend(response, deviceUiFooter()) || !deviceUiAppend(response, "</body></html>") || !deviceUiComplete(response)) {
            web_.send(202, "text/plain; charset=utf-8", "换网请求已接收；页面未完整生成，请稍后打开/wifi核对结果，勿重复提交"); return;
        }
        web_.send(202, "text/html; charset=utf-8", response);
    }
    String page() {
        bool sensor = strcmp(role_, "TempSensor") == 0;
        bool pending = scheduled_ || request_ || trial_;
        String out = deviceUiStart("网络设置", "wifi", sensor);
        if (!out.length()) return String();
        if (!deviceUiAppend(out, R"UINET(<main id="main" tabindex="-1"><div class="page-heading"><div><span class="eyebrow">设备设置 / 网络连接</span><h1>网络设置</h1><p class="subtitle">更换设备的2.4GHz WiFi。先试连，稳定后再保存。</p></div><a class="text-link" href="/wifi">刷新网络状态</a></div><div class="network-layout"><form class="panel network-form" method="post" action="/wifi"><div class="numbered-heading"><span class="section-number">01</span><div><h2>连接到 WiFi</h2><p class="section-note">)UINET")) return String();
        if (!deviceUiAppend(out, sensor ? "当前设置检测节点" : "当前设置控制节点")) return String();
        if (!deviceUiAppend(out, "</p></div></div><input type=\"hidden\" name=\"csrf\" value=\"" + csrf_ + "\"><div class=\"field\"><label for=\"wifi-ssid\">2.4GHz WiFi名称</label><input id=\"wifi-ssid\" name=\"ssid\" maxlength=\"32\" required value=\"" + html(active_.ssid) + "\"><p class=\"hint\">最多32个UTF-8字节，中文通常每字3字节；保留名称中的合法空格。</p></div>")) return String();
        if (!deviceUiAppend(out, R"UINET(<div class="field"><label for="wifi-password">WiFi密码</label><input id="wifi-password" name="password" type="password" maxlength="63" autocomplete="new-password"><p class="hint">8～63位可打印ASCII字符。同名网络留空保留密码，换名需重新输入；已保存的密码不会显示。</p></div><label class="check-row"><input id="wifi-open" type="checkbox" name="open" value="1")UINET")) return String();
        if (!deviceUiAppend(out, active_.ssid[0] && !active_.password[0] ? " checked" : "")) return String();
        if (!deviceUiAppend(out, "><span><strong>使用无密码开放网络</strong><small>仅在明确需要时勾选</small></span></label>")) return String();
        if (!deviceUiAppend(out, R"UINET(<p class="inline-note">新网络稳定连接2秒后才保存；试连约90秒失败会回退旧配置。换网不清除温控参数。本机任务继续运行不等于两板通信不中断；控制板换网保护最多90秒，期间不自动喷水，到期仍无有效数据则正常进入看护。</p><div class="commit-bar"><button type="submit")UINET")) return String();
        if (!deviceUiAppend(out, pending ? " disabled" : "")) return String();
        if (!deviceUiAppend(out, ">试连并保存</button><a class=\"text-link\" href=\"/\">返回首页</a></div><p id=\"wifi-message\" role=\"status\">")) return String();
        if (pending) if (!deviceUiAppend(out, "换网处理中，请稍后刷新查询结果；当前试连SSID：" + html(candidate_.ssid))) return String();
        if (!deviceUiAppend(out, "</p></form><aside>")) return String();
        String status = statusPanel();
        if (!status.length() || !deviceUiAppend(out, status) || !deviceUiAppend(out, statusScript()) || !deviceUiAppend(out, "<section class=\"panel network-status\" style=\"margin-top:16px\"><h2>更换网络前</h2><ol class=\"steps\"><li>两板必须在同一2.4GHz网络或无线信道。</li><li>先设置检测板，再设置控制板。</li><li>配网成功后复制访问地址，热点保留5分钟。</li></ol><p class=\"inline-note warning\">页面无账号认证，HTTP不加密；备用热点为开放网络，附近设备可直接连入。只在可信现场使用。</p></section></aside></div></main>")) return String();
        if (!deviceUiAppend(out, "<script>(()=>{'use strict';const form=document.querySelector('form'),ssid=document.getElementById('wifi-ssid'),password=document.getElementById('wifi-password'),open=document.getElementById('wifi-open'),button=form.querySelector('button'),original=ssid.value;let sending=false;let pending=")) return String();
        if (!deviceUiAppend(out, pending ? "true" : "false")) return String();
        if (!deviceUiAppend(out, ";const hasPassword=")) return String();
        if (!deviceUiAppend(out, active_.password[0] ? "true" : "false")) return String();
        if (!deviceUiAppend(out, R"JS(;function validate(){ssid.setCustomValidity('');password.setCustomValidity('');password.disabled=open.checked;
if(!ssid.value||new TextEncoder().encode(ssid.value).length>32||/[\x00-\x1f\x7f]/.test(ssid.value))ssid.setCustomValidity('WiFi名称需1～32个UTF-8字节且不能含控制字符');
const keep=!password.value&&ssid.value===original&&hasPassword;if(!open.checked&&!keep&&!/^[\x20-\x7e]{8,63}$/.test(password.value))password.setCustomValidity('请输入8～63位ASCII密码；同名网络可留空保留，开放网络请明确勾选');}
document.addEventListener('network-status',e=>{pending=e.detail.pending;button.disabled=pending||sending;if(!pending&&!sending)document.getElementById('wifi-message').textContent='';});form.addEventListener('input',validate);form.addEventListener('change',validate);form.addEventListener('submit',e=>{validate();if(pending||sending||!form.reportValidity()){e.preventDefault();return;}sending=true;button.disabled=true;document.getElementById('wifi-message').textContent='正在提交试连请求，请勿重复提交；没有收到成功结果时请先核对网络状态。';});window.addEventListener('pageshow',()=>{sending=false;button.disabled=pending;validate();});validate();})();</script>)JS")) return String();
        if (!deviceUiAppend(out, deviceUiFooter())) return String();
        if (!deviceUiAppend(out, "</body></html>")) return String();
        if (!deviceUiComplete(out) || out.indexOf(csrf_) < 0) return String();
        return out;
    }

public:
    NetworkPortal(WebServer& web, const char* role) : web_(web), role_(role) {}
    void begin() {
        active_.version = 2;
        Preferences prefs;
        if (prefs.begin("network-v4", false)) {
            Profile saved = {};
            if (prefs.getBytesLength("profile") == sizeof(saved) && prefs.getBytes("profile", &saved, sizeof(saved)) == sizeof(saved)
                && saved.version == 2 && saved.ssid[32] == 0 && saved.password[63] == 0) active_ = saved;
            else if (prefs.getBytesLength("profile") == sizeof(LegacyProfile)) {
                LegacyProfile old = {};
                if (prefs.getBytes("profile", &old, sizeof(old)) == sizeof(old) && old.version == 1
                    && old.ssid[32] == 0 && old.password[63] == 0) {
                    strlcpy(active_.ssid, old.ssid, sizeof(active_.ssid));
                    strlcpy(active_.password, old.password, sizeof(active_.password));
                    // 迁移不改原温控参数；若NVS写失败，下次仍可从旧布局恢复。
                    if (prefs.putBytes("profile", &active_, sizeof(active_)) != sizeof(active_)) Serial.println("WiFi配置迁移未持久化，仍使用已恢复凭据");
                }
            }
            // 备用热点改为开放网络，不再需要口令；清理旧版本留下的ap-pass。
            if (prefs.isKey("ap-pass") && !prefs.remove("ap-pass")) Serial.println("旧热点口令清理失败，可忽略（不再用于连接）");
            prefs.end();
        }
        csrf_ = randomSecret(); candidate_ = active_;
        String mac = WiFi.macAddress(); mac.replace(":", "");
        apName_ = String(role_) + "-" + mac.substring(mac.length() - 6);
        hostname_ = String(strcmp(role_, "TempSensor") == 0 ? "temp-sensor-" : "temp-controller-") + mac.substring(mac.length() - 6);
        hostname_.toLowerCase();
        Serial.printf("固定访问地址: http://%s.local/（手机需连接同一局域网）\n", hostname_.c_str());
        // HardwareSerial无setTxTimeoutMs API；仅setup提示热点名称，口令不再使用。
        Serial.printf("备用热点: %s（开放网络，无需密码）；离线访问 http://192.168.4.1/wifi\n", apName_.c_str());
        const char* headers[] = {"X-CSRF-Token"}; web_.collectHeaders(headers, 1);
        web_.on("/wifi", HTTP_GET, [this]() {
            if (!authorize()) return; String body = page();
            if (!body.length()) { web_.send(503, "text/plain; charset=utf-8", "网页内存不足，未生成完整页面；本地控制继续运行，请稍后重试"); return; }
            web_.send(200, "text/html; charset=utf-8", body);
        });
        web_.on("/wifi", HTTP_POST, [this]() { saveRequest(); });
        web_.on("/wifi/status", HTTP_GET, [this]() {
            if (!authorize()) return;
            String body = statusPanel();
            if (!body.length()) { web_.send(503, "text/plain; charset=utf-8", "网络状态暂时不可用，请稍后重试"); return; }
            web_.send(200, "text/html; charset=utf-8", body);
        });
        startFallback();
    }
    bool authorize(bool write=false) {
        // 不使用账号密码认证。仅对写请求检查页面防误触令牌。
        web_.sendHeader("Cache-Control", "no-store");
        if (write && (!csrf_.length() || (web_.arg("csrf") != csrf_ && web_.header("X-CSRF-Token") != csrf_))) {
            web_.send(403, "text/plain; charset=utf-8", "页面凭据已过期，请刷新页面后再试"); return false;
        }
        return true;
    }
    String csrf() const { return csrf_; }
    const char* ssid() const { return candidate_.ssid; }
    const char* password() const { return candidate_.password; }
    bool requested() const { return request_; }
    bool fallbackActive() const { return ap_; }
    void consumeRequest() { request_ = false; }
    bool stationDisconnected() const {
        wifi_ap_record_t ap = {};
        return WiFi.status() != WL_CONNECTED && esp_wifi_sta_get_ap_info(&ap) == ESP_ERR_WIFI_NOT_CONNECT;
    }
    bool credentialsMatch() const {
        wifi_config_t config = {};
        uint8_t ssid[32] = {}, password[64] = {};
        strncpy((char*)ssid, candidate_.ssid, sizeof(ssid));
        strncpy((char*)password, candidate_.password, sizeof(password));
        return esp_wifi_get_config(WIFI_IF_STA, &config) == ESP_OK &&
               memcmp(config.sta.ssid, ssid, sizeof(ssid)) == 0 &&
               memcmp(config.sta.password, password, sizeof(password)) == 0;
    }
    bool beginConnection() {
        attemptAccepted_ = attemptDownSeen_ = connectedSeen_ = false;
        if (!candidate_.ssid[0]) return false;
        if (!stationDisconnected()) { message_ = "旧关联尚未确认断开，未启动/验证候选连接"; return false; }
        const wl_status_t result = WiFi.begin(candidate_.ssid, candidate_.password);
        if (result == WL_CONNECT_FAILED || !credentialsMatch()) {
            message_ = "WiFi连接启动或配置核验失败：候选凭据未确认，等待重试"; return false;
        }
        attemptAccepted_ = true;
        // 必须在本次begin后仍观察到无关联，再等它建立连接；不把立即残留的同名旧连接当成功。
        attemptDownSeen_ = stationDisconnected();
        return true;
    }
    bool needsTrialAttempt() const { return trial_ && !(attemptAccepted_ && attemptDownSeen_); }
    void setChangeStartHandler(void (*handler)(uint32_t)) { changeStartHandler_ = handler; }
    void abortChange(const char* reason) {
        candidate_ = active_; scheduled_ = request_ = trial_ = false;
        attemptAccepted_ = attemptDownSeen_ = false;
        connectedSeen_ = ssidMatches_ = ssidCheckDone_ = false;
        message_ = reason; // 不写NVS，也不立即重新进入失败的STOPPING循环
    }
    void startFallback(uint8_t channel = 1) {
        if (ap_) return;
        uint32_t now = millis();
        if (apAttempted_ && (uint32_t)(now - apAttemptAt_) < 30000) return;
        apAttempted_ = true; apAttemptAt_ = now; // 失败也节流，且在驱动调用前记录
        if (!WiFi.mode(WIFI_AP_STA)) { message_ = "备用热点模式启动失败，30秒后重试"; return; }
        if (channel < 1 || channel > 14) channel = 1;
        // 空口令=开放热点（WIFI_AUTH_OPEN），手机直接连接，无需输入密码。
        ap_ = WiFi.softAP(apName_.c_str(), nullptr, channel);
        if (!ap_) message_ = "备用热点启动失败，30秒后重试";
    }
    void tick() {
        uint32_t now = millis();
        if (scheduled_ && (uint32_t)(now - scheduledAt_) >= 500) {
            scheduled_ = false; request_ = true; trial_ = true; trialAt_ = now; connectedSeen_ = false;
        }
        if (trial_ && attemptAccepted_ && !attemptDownSeen_ && stationDisconnected() && credentialsMatch()) attemptDownSeen_ = true;
        bool associated = !scheduled_ && !request_ && WiFi.status() == WL_CONNECTED &&
                          (!trial_ || (attemptAccepted_ && attemptDownSeen_ && credentialsMatch()));
        if (!associated) { ssidMatches_ = false; ssidCheckDone_ = false; }
        else if (!ssidCheckDone_ || (uint32_t)(now - ssidCheckedAt_) >= 1000) {
            ssidMatches_ = WiFi.SSID() == candidate_.ssid;
            ssidCheckedAt_ = now; ssidCheckDone_ = true;
        }
        bool connected = associated && ssidMatches_ && hasAddress();
        if (connected) {
            if (!connectedSeen_) { connectedSeen_ = true; connectedAt_ = now; apCloseAttempted_ = hotspotExpired_ = false; }
            if (!hotspotExpired_ && uint32_t(now - connectedAt_) < hotspotKeepMs) startFallback((uint8_t)WiFi.channel());
            if (trial_ && (uint32_t)(now - connectedAt_) >= 2000) {
                Preferences prefs;
                bool ok = prefs.begin("network-v4", false);
                if (ok) {
                    Profile verify = {};
                    ok = prefs.putBytes("profile", &candidate_, sizeof(candidate_)) == sizeof(candidate_);
                    ok = ok && prefs.getBytes("profile", &verify, sizeof(verify)) == sizeof(verify) && memcmp(&candidate_, &verify, sizeof(verify)) == 0;
                    prefs.end();
                }
                if (ok) { active_ = candidate_; trial_ = false; connectedAt_ = now; message_ = "新网络已连接并保存，重启后仍使用此配置"; }
                else rollback("NVS保存或核验失败，已回退旧网络；重启前请核对存储配置");
            }
            if (!pending() && uint32_t(now - connectedAt_) >= hotspotKeepMs) hotspotExpired_ = true;
            if (ap_ && !pending() && hotspotExpired_ &&
                (!apCloseAttempted_ || uint32_t(now - apCloseAttemptAt_) >= 30000)) {
                apCloseAttempted_ = true; apCloseAttemptAt_ = now;
                if (WiFi.softAPdisconnect(false)) ap_ = false; // 保留STA/ESP-NOW无线电；失败限频重试
            }
        } else connectedSeen_ = false;
        if (trial_ && (uint32_t)(now - trialAt_) >= trialTimeoutMs) rollback("新网络未能稳定连接，已恢复旧配置，请检查密码/信号");
        maintainMdns(now);
    }
};
