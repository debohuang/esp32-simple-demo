/*
 * ESP32 + 0.96寸 OLED (SSD1306) 网络时钟 —— 网页配置版
 *
 * 功能：
 *   1. OLED 显示日期 / 时间 / 中文星期
 *   2. 手机或电脑浏览器访问设备 IP（或 http://clock.local）即可配置：
 *      WiFi 名称密码、日期/时间字号、是否显示秒
 *   3. 配置保存在 NVS(Flash)，掉电不丢；程序每 5 秒定时检查配置是否更新，
 *      没有新配置就沿用上次保存的配置
 *   4. 每 5 分钟把当前时间写入 Flash；重启后若无网络，先用上次保存的时间
 *      继续走内部时钟，联网后再被 NTP 校准
 *   5. WiFi 连不上时自动开启热点 OLED-Clock-Setup（密码 12345678），
 *      手机连上该热点后访问 http://192.168.4.1 即可配置
 *
 * 接线（四脚 OLED -> ESP32）：
 *   GND -> GND   VDD -> 3V3（不要接 5V！）   SCK -> GPIO22   SDA -> GPIO21
 */

#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include "weekdays.h"          // 中文星期点阵（由 tools/gen_weekdays.py 生成）

// ===== 屏幕参数 =====
#define SCREEN_WIDTH   128
#define SCREEN_HEIGHT  64
#define OLED_RESET     -1
#define SCREEN_ADDRESS 0x3C      // 若黑屏可改 0x3D

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
WebServer   server(80);
Preferences prefs;

// ===== 编译期默认值（Flash 里没有任何配置时使用）=====
#define DEFAULT_SSID "k70"
#define DEFAULT_PASS "55566677"

// ===== 配置（运行时从 NVS 加载）=====
char     ssid[33]     = DEFAULT_SSID;
char     pass[65]     = DEFAULT_PASS;
uint8_t  dateSize     = 2;        // 日期字号 1~2
uint8_t  timeSize     = 3;        // 时间字号 2~3
bool     showSec      = true;     // 是否显示秒
uint32_t cfgVer       = 0;        // 配置版本号，网页保存后 +1

// ===== 状态 =====
bool     apActive      = false;   // 是否已开启配置热点
bool     pendingWifi   = false;   // 配置有更新，需要重连
bool     ntpStarted    = false;
uint32_t lastBeginMs   = 0;       // 上次发起 WiFi 连接的时刻
uint8_t  staFails      = 0;       // 连续重连失败次数

// ===== 循环节拍 =====
uint32_t lastDrawMs    = 0;
uint32_t lastTaskMs    = 0;
uint32_t lastSaveMs    = 0;

const char* apSsid = "OLED-Clock-Setup";
const char* apPass = "12345678";

// ===== NTP 时间服务器 =====
const char* ntpServer1 = "ntp.aliyun.com";
const char* ntpServer2 = "cn.pool.ntp.org";
const char* ntpServer3 = "pool.ntp.org";

const long gmtOffset_sec  = 8 * 3600;   // 北京时间
const int  daylightOffset = 0;

// ============================================================
// 工具函数
// ============================================================
String htmlEsc(const String& s) {
  String o; o.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if      (c == '&')  o += "&amp;";
    else if (c == '<')  o += "&lt;";
    else if (c == '>')  o += "&gt;";
    else if (c == '"')  o += "&quot;";
    else                o += c;
  }
  return o;
}

String jsonEsc(const String& s) {
  String o = s;
  o.replace("\\", "\\\\");
  o.replace("\"", "\\\"");
  return o;
}

// ============================================================
// 配置的加载 / 保存（NVS）
// ============================================================
void loadConfig() {
  strlcpy(ssid, prefs.getString("ssid", DEFAULT_SSID).c_str(), sizeof(ssid));
  strlcpy(pass, prefs.getString("pass", DEFAULT_PASS).c_str(), sizeof(pass));
  dateSize = prefs.getUChar("dsz", 2);
  timeSize = prefs.getUChar("tsz", 3);
  showSec  = prefs.getBool("sec", true);
  cfgVer   = prefs.getUInt("ver", 0);
  Serial.printf("[CFG] ver=%u ssid=%s dsz=%u tsz=%u sec=%d\n",
                cfgVer, ssid, dateSize, timeSize, showSec);
}

void saveConfig(const char* s, const char* p, uint8_t ds, uint8_t ts, bool sec) {
  prefs.putString("ssid", s);
  prefs.putString("pass", p);
  prefs.putUChar("dsz", ds);
  prefs.putUChar("tsz", ts);
  prefs.putBool("sec", sec);
  cfgVer = prefs.getUInt("ver", 0) + 1;
  prefs.putUInt("ver", cfgVer);
  loadConfig();                    // 立即回读到全局变量
}

// ============================================================
// WiFi 管理
// ============================================================
void startAp() {
  if (apActive) return;
  apActive = true;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apSsid, apPass);
  Serial.printf("[AP] 热点已开启: %s 密码:%s 配置页: http://192.168.4.1\n",
                apSsid, apPass);
}

void stopAp() {
  if (!apActive) return;
  apActive = false;
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  Serial.println("[AP] 热点已关闭");
}

void doWifiConnect() {
  pendingWifi = false;
  lastBeginMs = millis();
  WiFi.disconnect(false, true);
  WiFi.mode(apActive ? WIFI_AP_STA : WIFI_STA);
  WiFi.begin(ssid, pass[0] ? pass : NULL);
  Serial.printf("[WiFi] 正在连接 %s ...\n", ssid);
}

void wifiTask() {
  if (WiFi.status() == WL_CONNECTED) {
    staFails = 0;
    if (!ntpStarted) {
      ntpStarted = true;
      configTime(gmtOffset_sec, daylightOffset, ntpServer1, ntpServer2, ntpServer3);
    }
    if (apActive) stopAp();                       // STA 稳定后关闭热点
    return;
  }
  // 未连接：超时后重试；连续失败 2 次则开热点兜底
  if (millis() - lastBeginMs > 20000) {
    staFails++;
    if (staFails >= 2 && !apActive) startAp();
    doWifiConnect();
  }
}

// ============================================================
// 网页配置服务
// ============================================================
const char PAGE_MAIN[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>OLED时钟配置</title>
<style>
body{font-family:-apple-system,sans-serif;max-width:420px;margin:16px auto;padding:0 12px;color:#222}
h2{text-align:center}
label{display:block;margin:12px 0 4px;font-size:14px}
input,select{width:100%;box-sizing:border-box;padding:10px;font-size:16px;border:1px solid #ccc;border-radius:6px}
button{width:100%;margin-top:18px;padding:12px;font-size:16px;background:#0a84ff;color:#fff;border:0;border-radius:6px}
.tip{font-size:12px;color:#888;line-height:1.5}
</style></head><body>
<h2>OLED 时钟配置</h2>
<p class="tip">当前模式：{MODE}<br>设备 IP：{IP}</p>
<form action="/save" method="POST">
<label>WiFi 名称 (SSID)</label>
<input name="ssid" list="wl" value="{SSID}" maxlength="32" required>
<datalist id="wl"></datalist>
<label>WiFi 密码（留空 = 开放网络）</label>
<input name="pass" type="password" value="{PASS}" maxlength="64">
<label>日期字号</label>
<select name="dsz">
<option value="1"{D1}>小 (1)</option>
<option value="2"{D2}>大 (2)</option>
</select>
<label>时间字号</label>
<select name="tsz">
<option value="2"{T2}>中 (2)</option>
<option value="3"{T3}>大 (3)</option>
</select>
<label><input type="checkbox" name="sec" style="width:auto" {SEC}> 显示秒</label>
<button type="submit">保存并应用</button>
</form>
<p class="tip">保存后立即生效，配置存于板内 Flash，断电不丢。<br>
连板子热点时配置页地址为 192.168.4.1；正常联网后也可用 http://clock.local<br>
点击 WiFi 输入框可看到板子扫描到的附近网络。</p>
<script>
var done=false,dl=document.getElementById('wl');
fetch('/scan');
(function poll(){fetch('/scanresults').then(function(r){return r.json()}).then(function(a){
  if(a.length){dl.innerHTML=a.map(function(s){return '<option value="'+s.s+'">'}).join('');done=true;}
  if(!done)setTimeout(poll,1500);
}).catch(function(){setTimeout(poll,3000)});})();
</script>
</body></html>
)rawliteral";

void handleRoot() {
  String html;
  bool sta = (WiFi.status() == WL_CONNECTED);
  html += FPSTR(PAGE_MAIN);
  html.replace("{MODE}", apActive ? "热点模式(未连WiFi)" : (sta ? "WiFi已连接" : "连接WiFi中..."));
  html.replace("{IP}",   apActive ? WiFi.softAPIP().toString() : WiFi.localIP().toString());
  html.replace("{SSID}", htmlEsc(String(ssid)));
  html.replace("{PASS}", htmlEsc(String(pass)));
  html.replace("{D1}", dateSize == 1 ? " selected" : "");
  html.replace("{D2}", dateSize == 2 ? " selected" : "");
  html.replace("{T2}", timeSize == 2 ? " selected" : "");
  html.replace("{T3}", timeSize == 3 ? " selected" : "");
  html.replace("{SEC}", showSec ? "checked" : "");
  server.send(200, "text/html", html);
}

void handleSave() {
  String s = server.arg("ssid");
  s.trim();
  if (s.length() == 0 || s.length() > 32) {
    server.send(400, "text/html; charset=utf-8", "SSID 无效");
    return;
  }
  uint8_t ds = constrain(server.arg("dsz").toInt(), 1, 2);
  uint8_t ts = constrain(server.arg("tsz").toInt(), 2, 3);
  bool sec = (server.arg("sec") == "on" || server.arg("sec") == "1");
  saveConfig(s.c_str(), server.arg("pass").c_str(), ds, ts, sec);
  pendingWifi = true;              // 后台任务里自动重连，避免阻塞 HTTP 响应
  Serial.println("[CFG] 已保存新配置，稍后自动应用");
  server.send(200, "text/html; charset=utf-8",
    "<!DOCTYPE html><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<body style='font-family:sans-serif;text-align:center;margin-top:60px'>"
    "<h3>已保存，正在应用...</h3>"
    "<p>显示字号立即生效；若修改了 WiFi，板子会自动重连（约 10~30 秒），"
    "期间配置页可能暂时打不开，属正常现象。</p>"
    "<p><span id='c'>3</span> 秒后自动返回 <a href='/'>返回配置页</a></p>"
    "<script>var n=3;setInterval(function(){document.getElementById('c').textContent=--n;if(n<=0)location.href='/'},1000)</script>"
    "</body>");
}

void handleScan() {
  WiFi.scanNetworks(true /* async */);
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleScanResults() {
  int n = WiFi.scanComplete();
  String out = "[";
  if (n > 0) {
    // 收集后按信号强度排序（强的靠前），去重后最多取 15 个
    struct Net { String s; int32_t r; };
    Net nets[20];
    int cnt = 0;
    for (int i = 0; i < n && cnt < 20; i++) {
      String name = WiFi.SSID(i);
      if (name.length() == 0) continue;
      bool dup = false;
      for (int j = 0; j < cnt; j++)
        if (nets[j].s == name) { dup = true; break; }
      if (!dup) { nets[cnt].s = name; nets[cnt].r = WiFi.RSSI(i); cnt++; }
    }
    for (int i = 0; i < cnt; i++) {
      int best = i;
      for (int j = i + 1; j < cnt; j++)
        if (nets[j].r > nets[best].r) best = j;
      if (best != i) { Net t = nets[i]; nets[i] = nets[best]; nets[best] = t; }
    }
    for (int i = 0; i < cnt && i < 15; i++) {
      if (out.length() > 1) out += ",";
      out += "{\"s\":\"" + jsonEsc(nets[i].s) + "\",\"r\":" + String(nets[i].r) + "}";
    }
  }
  out += "]";
  server.send(200, "application/json", out);
}

void setupServer() {
  server.on("/",         HTTP_GET,  handleRoot);
  server.on("/save",     HTTP_POST, handleSave);
  server.on("/scan",     HTTP_GET,  handleScan);
  server.on("/scanresults", HTTP_GET, handleScanResults);
  server.onNotFound([]() { server.send(404, "text/plain; charset=utf-8", "404"); });
  server.begin();
  Serial.println("[WEB] 配置服务已启动");
}

// ============================================================
// 显示
// ============================================================
void drawClock(const struct tm& t) {
  display.clearDisplay();

  // 日期
  display.setTextSize(dateSize);
  display.setCursor(0, 0);
  display.printf("%04d-%02d-%02d",
                 t.tm_year + 1900, t.tm_mon + 1, t.tm_mday);

  // 时:分，底部对齐星期上方
  uint8_t timeY = SCREEN_HEIGHT - WD_H - timeSize * 8;
  display.setTextSize(timeSize);
  display.setCursor(0, timeY);
  display.printf("%02d:%02d", t.tm_hour, t.tm_min);

  // 秒：2 号字，右侧垂直居中于时:分
  if (showSec) {
    display.setTextSize(2);
    display.setCursor(100, timeY + (timeSize * 8 - 16) / 2);
    display.printf("%02d", t.tm_sec);
  }

  // 中文星期点阵
  display.drawBitmap((SCREEN_WIDTH - WD_W) / 2, SCREEN_HEIGHT - WD_H,
                     wd_bmp[t.tm_wday], WD_W, WD_H, SSD1306_WHITE);
  display.display();
}

void drawStatus() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setCursor(0, 8);
  if (WiFi.status() == WL_CONNECTED) {
    display.println("WiFi OK");
    display.print("IP: ");
    display.println(WiFi.localIP().toString());
    display.println("NTP sync...");
  } else if (apActive) {
    display.println("WiFi not connected");
    display.print("AP: ");
    display.println(apSsid);
    display.println("Config: 192.168.4.1");
  } else {
    display.println("Connecting WiFi...");
    display.print("SSID: ");
    display.println(ssid);
  }
  display.display();
}

// ============================================================
// 初始化
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(200);

  Wire.begin(21, 22);                    // SDA=21, SCL=22
  if (!display.begin(SSD1306_SWITCHCAPVCC, SCREEN_ADDRESS)) {
    Serial.println("SSD1306 初始化失败，请检查接线和 I2C 地址(0x3C/0x3D)");
    for (;;) delay(1000);
  }
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextWrap(false);

  // 读取 Flash 中上次保存的配置；没有则用编译期默认值
  prefs.begin("cfg", false);
  loadConfig();

  // 恢复上次保存的时间：无网络时也能先正常走时
  uint32_t ep = prefs.getUInt("epoch", 0);
  if (ep > 1700000000) {
    struct timeval tv = { (time_t)ep, 0 };
    settimeofday(&tv, nullptr);
    Serial.println("[TIME] 已恢复上次保存的时间");
  }

  // 首次连接 WiFi（阻塞 15 秒，失败则开热点兜底）
  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, pass[0] ? pass : NULL);
  Serial.printf("[WiFi] 正在连接 %s", ssid);
  int tries = 0;
  while (WiFi.status() != WL_CONNECTED && tries < 30) {
    delay(500);
    Serial.print(".");
    tries++;
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("[WiFi] 已连接，IP: ");
    Serial.println(WiFi.localIP());
    ntpStarted = true;
    configTime(gmtOffset_sec, daylightOffset, ntpServer1, ntpServer2, ntpServer3);
    if (MDNS.begin("clock")) {
      MDNS.addService("http", "tcp", 80);
      Serial.println("[MDNS] http://clock.local");
    }
  } else {
    Serial.println("[WiFi] 连接失败，开启配置热点");
    startAp();
    WiFi.begin(ssid, pass[0] ? pass : NULL);   // 后台继续尝试
    lastBeginMs = millis();
  }

  setupServer();
}

// ============================================================
// 主循环：非阻塞，网页服务 / 显示 / 定时任务并行
// ============================================================
void loop() {
  server.handleClient();                       // 每圈都处理网页请求

  uint32_t now = millis();

  // 200ms 刷新一次屏幕
  if (now - lastDrawMs >= 200) {
    lastDrawMs = now;
    time_t e = time(nullptr);
    struct tm t;
    localtime_r(&e, &t);
    if (t.tm_year + 1900 >= 2020) drawClock(t);   // 有有效时间（NTP 或恢复的）
    else                          drawStatus();
  }

  // 每 5 秒：定时获取配置更新 + WiFi 守护
  if (now - lastTaskMs >= 5000) {
    lastTaskMs = now;
    uint32_t v = prefs.getUInt("ver", 0);
    if (v != cfgVer) {                           // 检测到新配置
      loadConfig();
      pendingWifi = true;
      Serial.println("[CFG] 检测到新配置，准备应用");
    }
    if (pendingWifi) doWifiConnect();
    wifiTask();
  }

  // 每 5 分钟：把当前时间写入 Flash，掉电/重启后可恢复
  if (now - lastSaveMs >= 300000) {
    lastSaveMs = now;
    time_t e = time(nullptr);
    if (e > 1700000000) {
      prefs.putUInt("epoch", (uint32_t)e);
      Serial.println("[TIME] 时间已写入 Flash");
    }
  }
}
