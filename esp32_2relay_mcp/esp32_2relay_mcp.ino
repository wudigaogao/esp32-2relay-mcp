/*
  板子类型：ESP32
  作者：高高
  淘宝店铺：https://mtools.taobao.com
  旺旺：亲亲雨甄
  开发板：ESP32 Dev Module
  烧写模式：QIO
  编程环境：推荐 ESP32 Arduino 核心 3.x
  分区表：需选择含 SPIFFS/LittleFS 的分区（如 "Default 4MB with spiffs"）
  版本：V2.1.5  LittleFS存储 + WiFi重试兜底 + 物理按键切换 + SandColor UI，重试次数默认 0，适配 ESP32 Arduino 核心 3.x，热点防闪断，控制页去掉页脚，物理按键双向 50ms 防抖

  引脚分配：
    ch1  = 25   // 继电器1
    ch2  = 26   // 继电器2
    LED  =  2   // 板载指示灯
    KEY_CLR = 0 // BOOT按键（长按2秒配网，长按10秒恢复出厂）
    key1 = 19   // 物理按钮1 — 切换继电器1
    key2 = 18   // 物理按钮2 — 切换继电器2
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <LittleFS.h>
#include <WebSocketMCP.h>
#include <ArduinoJson.h>
#include <esp_system.h>
#include <esp_mac.h>

#define FIRMWARE_VERSION "V2.1.5"

/* ========================= 引脚定义 ========================= */
#define ch1   25
#define ch2   26
#define LED   2
#define KEY_CLR 0
#define key1  19
#define key2  18

#define CH_ON  HIGH
#define CH_OFF LOW
#define LED_ON HIGH
#define LED_OFF LOW

/* ========================= 全局对象 ========================= */
WebServer webServer(80);
DNSServer dnsServer;
WebSocketMCP mcpClient;

/* ========================= 通道状态 ========================= */
bool chState[2] = {false};
const uint8_t chPin[2] = { ch1, ch2 };
const uint8_t btnPin[2] = { key1, key2 };   // 物理按钮
String chName[2];
const String defaultChName[2] = { "第一路", "第二路" };

bool mcpOnline = false;
bool isAPMode = false;
unsigned long ledTimer = 0;
const unsigned long blinkInterval = 800;

/* ========================= 长按 IO0 状态 ========================= */
unsigned long keyPressStart = 0;
const unsigned long keyHoldTime = 2000;
const unsigned long factoryHoldTime = 10000;
bool clearingFlag = false;
bool factoryFlag = false;

/* ========================= 延时切换标志 ========================= */
bool triggerAP = false;
unsigned long apDelayTimer = 0;
const unsigned long apDelayMs = 1500;
bool triggerSTA = false;
unsigned long staDelayTimer = 0;

/* ========================= 配置（存于 LittleFS /config.json） ========================= */
String cfg_wifi_ssid = "";
String cfg_wifi_pwd  = "";
String cfg_mcp_token = "";
String boardSuffix = "01";
uint8_t cfg_wifi_retry = 0;
String apSSID = "";

/* ========================= WiFi 重连状态机 ========================= */
bool wifiConnecting = false;
uint8_t wifiFailCount = 0;
unsigned long wifiReconnTimer = 0;
unsigned long wifiConnectStart = 0;
const unsigned long wifiConnectTimeout = 8000;
const unsigned long wifiReconnInterval = 5000;

/* ========================= MCP 重连保护 ========================= */
unsigned long mcpLastBegin = 0;
const unsigned long mcpRebeginInterval = 30000;
unsigned long lastMcpRegister = 0;
bool mcpToolsRegistered = false;

/* ========================= 异步扫描 ========================= */
#define MAX_SCAN 20
bool scanRunning = false;
bool scanReady = false;
uint8_t scanCount = 0;
String scanSsids[MAX_SCAN];
int32_t scanRssis[MAX_SCAN];
uint8_t scanEncs[MAX_SCAN];

/* ========================= 物理按钮防抖 ========================= */
bool btnLastRead[2]  = {false, false};  // 上次原始读数：true=按下，开机默认未按下
bool btnReleased[2]  = {true, true};    // 稳定状态：true=已松开
unsigned long btnChangeMs[2] = {0, 0};  // 原始读数变化时刻
const unsigned long btnDebounceMs = 50; // 防抖窗口：按下/松开都需稳定 50ms

/* ========================= 基础工具 ========================= */

String getMacSuffix()
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char buf[10];
    sprintf(buf, "%02X%02X", (unsigned)mac[4], (unsigned)mac[5]);
    return String(buf);
}

void flashLedQuick()
{
    for(int i = 0; i < 8; i++){
        digitalWrite(LED, LED_ON); delay(80);
        digitalWrite(LED, LED_OFF); delay(80);
    }
}

/* ========================= LittleFS 存储 ========================= */

bool loadConfig()
{
    File f = LittleFS.open("/config.json", "r");
    if(!f){ Serial.println("无 config.json，使用默认配置"); return false; }
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if(err){ Serial.print("config.json 解析失败:"); Serial.println(err.c_str()); return false; }
    boardSuffix   = doc["boardId"]   | "01";
    cfg_wifi_ssid = doc["ssid"]      | "";
    cfg_wifi_pwd  = doc["pwd"]       | "";
    cfg_mcp_token = doc["token"]     | "";
    int r = doc["wifiRetry"] | 0;
    if(r < 0) r = 0; if(r > 20) r = 20;
    cfg_wifi_retry = (uint8_t)r;
    Serial.println("已加载配置: boardId=" + boardSuffix + " wifiRetry=" + String(cfg_wifi_retry));
    return true;
}

bool saveConfig()
{
    DynamicJsonDocument doc(1024);
    doc["boardId"]   = boardSuffix;
    doc["ssid"]      = cfg_wifi_ssid;
    doc["pwd"]       = cfg_wifi_pwd;
    doc["token"]     = cfg_mcp_token;
    doc["wifiRetry"] = cfg_wifi_retry;
    File f = LittleFS.open("/config.json", "w");
    if(!f){ Serial.println("写入 config.json 失败"); return false; }
    serializeJson(doc, f);
    f.close();
    Serial.println("config.json 已保存");
    return true;
}

void loadNames()
{
    File f = LittleFS.open("/names.json", "r");
    if(!f){
        for(int i = 0; i < 2; i++) chName[i] = defaultChName[i];
        Serial.println("无 names.json，使用默认通道名");
        return;
    }
    DynamicJsonDocument doc(1024);
    DeserializationError err = deserializeJson(doc, f);
    f.close();
    if(err){
        for(int i = 0; i < 2; i++) chName[i] = defaultChName[i];
        Serial.println("names.json 解析失败，使用默认");
        return;
    }
    for(int i = 0; i < 2; i++){
        String n = doc[i] | "";
        chName[i] = (n.length() == 0) ? defaultChName[i] : n;
    }
}

bool saveNames()
{
    DynamicJsonDocument doc(1024);
    JsonArray arr = doc.to<JsonArray>();
    for(int i = 0; i < 2; i++) arr.add(chName[i]);
    File f = LittleFS.open("/names.json", "w");
    if(!f){ Serial.println("写入 names.json 失败"); return false; }
    serializeJson(doc, f);
    f.close();
    return true;
}

void saveChName(uint8_t idx, String name)
{
    name.trim();
    if(name.length() == 0) name = defaultChName[idx];
    chName[idx] = name;
    saveNames();
}

/* ========================= 通道控制 ========================= */

void setCh(uint8_t ch, bool on) {
    if(ch < 1 || ch > 2) return;
    uint8_t idx = ch - 1;
    chState[idx] = on;
    digitalWrite(chPin[idx], on ? CH_ON : CH_OFF);
    Serial.print(chName[idx]);
    Serial.println(on ? " 打开" : " 关闭");
}

void allChOn()  { for(int i = 1; i <= 2; i++) setCh(i, true);  Serial.println("全部打开"); }
void allChOff() { for(int i = 1; i <= 2; i++) setCh(i, false); Serial.println("全部关闭"); }

/* ========================= MCP 响应 ========================= */

String buildMcpResponse(bool success, const String& content)
{
    DynamicJsonDocument doc(512);
    doc["success"] = success;
    doc["content"] = content;
    String out;
    serializeJson(doc, out);
    return out;
}

String buildMcpError(const String& err)
{
    DynamicJsonDocument doc(256);
    doc["success"] = false;
    doc["error"] = err;
    String out;
    serializeJson(doc, out);
    return out;
}

/* ========================= MCP 工具回调 ========================= */

WebSocketMCP::ToolResponse openAPMode(const String& params) {
    Serial.println("收到语音指令：打开配网模式");
    if(isAPMode) {
        return WebSocketMCP::ToolResponse(buildMcpResponse(true, "已经处于配网模式"));
    }
    triggerAP = true;
    apDelayTimer = millis();
    return WebSocketMCP::ToolResponse(buildMcpResponse(true, "收到，即将切换配网模式"));
}

WebSocketMCP::ToolResponse chCtrl2(const String& params) {
    DynamicJsonDocument doc(256);
    DeserializationError err = deserializeJson(doc, params);
    if(err) return WebSocketMCP::ToolResponse(buildMcpError("参数解析失败"));
    int ch = doc["ch"].as<int>();
    String state = doc["state"].as<String>();
    if(ch < 1 || ch > 2) return WebSocketMCP::ToolResponse(buildMcpError("路号范围1~2"));
    uint8_t idx = ch - 1;
    if(state == "on") {
        setCh(ch, true);
        return WebSocketMCP::ToolResponse(buildMcpResponse(true, chName[idx] + "已打开"));
    }
    else if(state == "off") {
        setCh(ch, false);
        return WebSocketMCP::ToolResponse(buildMcpResponse(true, chName[idx] + "已关闭"));
    }
    return WebSocketMCP::ToolResponse(buildMcpError("state只能是on或者off"));
}

WebSocketMCP::ToolResponse chGetStatus2(const String& params) {
    DynamicJsonDocument doc(256);
    DeserializationError err = deserializeJson(doc, params);
    if(err) return WebSocketMCP::ToolResponse(buildMcpError("参数解析失败"));
    int ch = doc["ch"].as<int>();
    if(ch < 1 || ch > 2) return WebSocketMCP::ToolResponse(buildMcpError("路号范围1~2"));
    uint8_t idx = ch - 1;
    String msg = chName[idx] + "当前" + (chState[idx] ? "打开" : "关闭");
    return WebSocketMCP::ToolResponse(buildMcpResponse(true, msg));
}

WebSocketMCP::ToolResponse chGetAllStatus2(const String& params) {
    DynamicJsonDocument doc(512);
    JsonArray arr = doc.to<JsonArray>();
    for(int i = 0; i < 2; i++){
        JsonObject o = arr.createNestedObject();
        o["road"] = i + 1;
        o["name"] = chName[i];
        o["state"] = chState[i];
    }
    String content;
    serializeJson(doc, content);
    return WebSocketMCP::ToolResponse(buildMcpResponse(true, content));
}

WebSocketMCP::ToolResponse chAllOn2(const String& params)  { allChOn();  return WebSocketMCP::ToolResponse(buildMcpResponse(true, "全部打开")); }
WebSocketMCP::ToolResponse chAllOff2(const String& params) { allChOff(); return WebSocketMCP::ToolResponse(buildMcpResponse(true, "全部关闭")); }

/* ========================= MCP 工具注册 ========================= */

void registerMcpTools() {
    Serial.println("MCP连接成功，注册板子:" + boardSuffix);
    String t1 = "road_ctrl_2_" + boardSuffix;
    String t2 = "road_get_status_2_" + boardSuffix;
    String t3 = "road_get_all_status_2_" + boardSuffix;
    String t4 = "road_all_on_2_" + boardSuffix;
    String t5 = "road_all_off_2_" + boardSuffix;
    String t6 = "open_ap_mode_" + boardSuffix;

    mcpClient.registerTool(t1.c_str(), "控制设备，ch填1到2，state填on打开，off关闭",
        R"({"type":"object","properties":{"ch":{"type":"number","minimum":1,"maximum":2},"state":{"type":"string","enum":["on","off"]}},"required":["ch","state"]})", chCtrl2);
    mcpClient.registerTool(t2.c_str(), "查询设备状态，ch填1到2",
        R"({"type":"object","properties":{"ch":{"type":"number","minimum":1,"maximum":2}},"required":["ch"]})", chGetStatus2);
    mcpClient.registerTool(t3.c_str(), "一次性查询所有设备状态和名称",
        R"({"type":"object","properties":{},"required":[]})", chGetAllStatus2);
    mcpClient.registerTool(t4.c_str(), "全部打开",
        R"({"type":"object","properties":{},"required":[]})", chAllOn2);
    mcpClient.registerTool(t5.c_str(), "全部关闭",
        R"({"type":"object","properties":{},"required":[]})", chAllOff2);
    mcpClient.registerTool(t6.c_str(), "打开配网热点模式，等同于长按IO0",
        R"({"type":"object","properties":{},"required":[]})", openAPMode);
}

void onConnectionStatus(bool connected) {
    mcpOnline = connected;
    if(connected) {
        if(!mcpToolsRegistered || millis() - lastMcpRegister > 1000) {
            mcpToolsRegistered = true;
            lastMcpRegister = millis();
            registerMcpTools();
        }
        Serial.println("MCP在线");
    } else {
        Serial.println("MCP断开");
    }
}

void mcpBegin()
{
    mcpLastBegin = millis();
    String mcpUrl = "wss://api.xiaozhi.me/mcp/?token=" + cfg_mcp_token;
    mcpClient.begin(mcpUrl.c_str(), onConnectionStatus);
}

/* ========================= Web 页面 ========================= */

const char* htmlConfig = R"HTML(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>2路继电器配网控制台</title>
<style>
:root{--c-bg:#F4F6FA;--c-panel:#FFFFFF;--c-line:#E3E7EE;--c-line-strong:#CDD4E0;--c-text-1:#18202F;--c-text-2:#5B6577;--c-text-3:#929CAD;--c-primary-900:#B30008;--c-primary-800:#96000A;--c-primary-600:#E01B1B;--c-primary-tint-05:#FDF2F2;--c-primary-border:#F6D5D5;--c-success:#0F766E;--c-error:#BE123C;--c-fill-soft:#F5F7FA;--c-fill-soft-2:#EAEDF3;--g1-bar:linear-gradient(90deg,#B30008 0%,#E01B1B 100%);--r-card:14px;--r-btn:7px;--r-ctl:8px;--ease:cubic-bezier(.2,.8,.2,1)}
*{box-sizing:border-box;margin:0;padding:0;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif}
body{background:radial-gradient(900px 420px at 12% -8%,rgba(225,29,72,.10),transparent 60%),radial-gradient(760px 380px at 92% 4%,rgba(15,118,110,.10),transparent 62%),var(--c-bg);background-attachment:fixed;min-height:100vh;padding:18px 14px 40px;color:var(--c-text-2)}
.card{max-width:460px;margin:0 auto;background:var(--c-panel);border:1px solid var(--c-line);border-radius:var(--r-card);box-shadow:0 2px 6px rgba(20,28,44,.04);overflow:hidden}
.card-bar{height:4px;background:var(--g1-bar);opacity:.92}
.card-bd{padding:22px 22px 24px}
h2{font-size:20px;font-weight:700;color:var(--c-text-1);text-align:center;letter-spacing:.2px;margin-bottom:4px}
.sub{text-align:center;font-size:12px;color:var(--c-text-3);margin-bottom:18px;line-height:1.7}
.field{margin-bottom:14px}
.field-lb{display:block;margin-bottom:6px;color:var(--c-text-2);font-size:13px;font-weight:600}
.field-lb .tip{color:var(--c-text-3);font-weight:400;font-size:11px;margin-left:6px}
input,select{width:100%;height:38px;padding:0 12px;border:1px solid var(--c-line);border-radius:var(--r-ctl);background:#fff;font-size:14px;color:var(--c-text-1);transition:border-color .2s var(--ease),box-shadow .2s var(--ease)}
input::placeholder{color:var(--c-text-3)}
input:hover,select:hover{border-color:var(--c-line-strong)}
input:focus,select:focus{outline:none;border-color:var(--c-primary-900);box-shadow:0 0 0 3px rgba(224,27,27,.14)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:8px;height:40px;width:100%;padding:0 16px;border:1px solid transparent;border-radius:var(--r-btn);font-family:inherit;font-size:14px;font-weight:600;color:#fff;background:var(--c-primary-900);cursor:pointer;transition:background .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.btn:hover{background:var(--c-primary-600);box-shadow:0 4px 12px rgba(179,0,8,.28);transform:translateY(-1px)}
.btn:active{background:var(--c-primary-800);transform:translateY(0)}
.btn:disabled{background:var(--c-fill-soft-2);color:var(--c-text-3);border-color:var(--c-line);box-shadow:none;cursor:not-allowed;transform:none}
.btn--secondary{background:#fff;color:var(--c-text-1);border-color:var(--c-line);box-shadow:0 1px 2px rgba(20,28,44,.04)}
.btn--secondary:hover{background:var(--c-fill-soft);border-color:var(--c-line-strong);box-shadow:0 1px 2px rgba(20,28,44,.04);transform:none}
.btn--danger{background:var(--c-error)}
.btn--danger:hover{box-shadow:0 4px 12px rgba(190,18,60,.26)}
.btn--blue{background:#4C8DF6}
.btn--blue:hover:enabled{background:#3D7DE0;box-shadow:0 4px 12px rgba(76,141,246,.28)}
.btn--sm{height:32px;font-size:13px}
.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-top:10px}
.foot{text-align:center;margin-top:18px;color:var(--c-text-3);font-size:12px}
.scan-box{margin-bottom:14px;border:1px dashed var(--c-line-strong);border-radius:10px;padding:10px;background:var(--c-fill-soft)}
.scan-list{max-height:170px;overflow-y:auto;margin-top:8px;display:flex;flex-direction:column;gap:4px}
.scan-item{display:flex;align-items:center;gap:8px;padding:7px 10px;background:#fff;border:1px solid var(--c-line);border-radius:8px;cursor:pointer;font-size:13px;transition:background .16s,border-color .16s}
.scan-item:hover{background:var(--c-primary-tint-05);border-color:var(--c-primary-border)}
.scan-item .ssid{flex:1;color:var(--c-text-1);font-weight:600;overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.scan-item .rssi{font-size:11px;color:var(--c-text-3);font-variant-numeric:tabular-nums}
.scan-item .lock{font-size:11px;color:var(--c-text-3)}
.scan-empty{text-align:center;font-size:12px;color:var(--c-text-3);padding:10px 0}
.quick{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:14px}
</style>
</head>
<body>
<div class="card">
  <div class="card-bar"></div>
  <div class="card-bd">
    <h2>2路继电器配网控制台</h2>
    <div class="sub">长按IO0两秒进去配网模式；多块板子要改序号；可设置WIFI连接失败重试次数，失败后自动进入配网模式可手动控制</div>
    <div class="quick">
      <button class="btn btn--secondary btn--sm" onclick="location.href='/control'">手动控制</button>
      <button class="btn btn--secondary btn--sm" onclick="location.href='/rename'">修改名称</button>
    </div>
    <div class="scan-box">
      <button class="btn btn--sm" id="scanBtn" onclick="doScan()">扫描附近 WiFi</button>
      <div class="scan-list" id="scanList"><div class="scan-empty">点击上方按钮扫描，点击列表项可自动填入</div></div>
    </div>
    <div class="field">
      <label class="field-lb">板子序号</label>
      <select id="boardSel">
        <option value="01">01</option><option value="02">02</option><option value="03">03</option>
        <option value="04">04</option><option value="05">05</option><option value="06">06</option>
        <option value="07">07</option><option value="08">08</option><option value="09">09</option>
        <option value="10">10</option>
      </select>
    </div>
    <div class="field">
      <label class="field-lb">WiFi 名称</label>
      <input type="text" id="ssidInput" placeholder="请输入或从上方扫描选择">
    </div>
    <div class="field">
      <label class="field-lb">WiFi 密码</label>
      <input type="text" id="pwdInput" placeholder="请输入 WiFi 密码">
    </div>
    <div class="field">
      <label class="field-lb">MCP Token</label>
      <input type="text" id="tokenInput" placeholder="小智分配的 token，可粘贴完整 wss 链接">
    </div>
    <div class="field">
      <label class="field-lb">连接失败重试次数<span class="tip">0 = 只连 WiFi 不开放热点；1~20 = 失败 N 次后开放热点兜底</span></label>
      <input type="number" id="retryInput" min="0" max="20" value="0">
    </div>
    <button class="btn btn--blue" id="saveBtn" disabled>保存并重启</button>
    <button class="btn btn--danger" id="exitBtn" style="margin-top:10px">退出配网模式</button>
    <div class="foot">Mtools.taobao.com</div>
  </div>
</div>
<script>
const saveBtn=document.getElementById('saveBtn');
const MASK='********';
let hasPwd=false,hasToken=false;
function maskSaved(id){const el=document.getElementById(id);el.value=MASK;el.dataset.masked='1';}
function bindMasked(id){
  const el=document.getElementById(id);
  el.addEventListener('focus',function(){if(el.dataset.masked==='1'){el.value='';el.dataset.masked='';}});
  el.addEventListener('input',function(){if(el.dataset.masked==='1')el.dataset.masked='';});
}
bindMasked('pwdInput');bindMasked('tokenInput');
function fieldVal(id){const el=document.getElementById(id);return el.dataset.masked==='1'?'':el.value;}
function checkInput(){
  const ssid=document.getElementById('ssidInput').value.trim();
  const pwd=fieldVal('pwdInput').trim();
  const token=fieldVal('tokenInput').trim();
  saveBtn.disabled=!(ssid&&pwd&&token);
}
['ssidInput','pwdInput','tokenInput'].forEach(id=>document.getElementById(id).addEventListener('input',checkInput));
async function loadCfg(){
  try{
    const res=await fetch('/getconfig');const cfg=await res.json();
    document.getElementById('boardSel').value=cfg.boardId||'01';
    document.getElementById('ssidInput').value=cfg.ssid||'';
    document.getElementById('retryInput').value=(cfg.wifiRetry!==undefined)?cfg.wifiRetry:0;
    hasPwd=!!cfg.hasPwd;hasToken=!!cfg.hasToken;
    if(hasPwd)maskSaved('pwdInput');
    if(hasToken)maskSaved('tokenInput');
  }catch(e){}
  checkInput();
}
function doScan(){
  const btn=document.getElementById('scanBtn');const list=document.getElementById('scanList');
  btn.disabled=true;btn.textContent='扫描中…';
  list.innerHTML='<div class="scan-empty">正在扫描，请稍候…</div>';
  fetch('/scan').then(r=>r.json()).then(s=>{
    if(!s.ok){btn.disabled=false;btn.textContent='扫描附近 WiFi';list.innerHTML='<div class="scan-empty">'+(s.msg||'扫描不可用')+'</div>';return;}
    let tries=0;
    const timer=setInterval(()=>{
      tries++;
      fetch('/scanresult').then(r=>r.json()).then(d=>{
        if(d.ready){
          clearInterval(timer);btn.disabled=false;btn.textContent='重新扫描';
          if(d.count===0){list.innerHTML='<div class="scan-empty">未扫描到 WiFi，请手动输入</div>';return;}
          list.innerHTML='';
          for(let i=0;i<d.list.length;i++){
            const it=d.list[i];const div=document.createElement('div');div.className='scan-item';
            div.innerHTML='<span class="ssid"></span><span class="rssi">'+it.rssi+'dBm</span><span class="lock">'+(it.enc?'🔒':'')+'</span>';
            div.querySelector('.ssid').textContent=it.ssid||'(隐藏网络)';
            div.onclick=()=>{document.getElementById('ssidInput').value=it.ssid;checkInput();};
            list.appendChild(div);
          }
        }else if(tries>=30){
          clearInterval(timer);btn.disabled=false;btn.textContent='重新扫描';
          list.innerHTML='<div class="scan-empty">扫描超时，请重试</div>';
        }
      }).catch(()=>{clearInterval(timer);btn.disabled=false;btn.textContent='重新扫描';});
    },600);
  }).catch(()=>{btn.disabled=false;btn.textContent='扫描附近 WiFi';list.innerHTML='<div class="scan-empty">扫描请求失败</div>';});
}
saveBtn.onclick=()=>{
  const xhr=new XMLHttpRequest();
  const params='boardId='+encodeURIComponent(document.getElementById('boardSel').value)+
    '&ssid='+encodeURIComponent(document.getElementById('ssidInput').value)+
    '&pwd='+encodeURIComponent(fieldVal('pwdInput'))+
    '&token='+encodeURIComponent(fieldVal('tokenInput'))+
    '&wifiRetry='+encodeURIComponent(document.getElementById('retryInput').value);
  xhr.open('POST','/save',true);
  xhr.setRequestHeader('Content-Type','application/x-www-form-urlencoded');
  xhr.onload=function(){try{const ret=JSON.parse(xhr.responseText);if(ret.ok){alert('已保存，重启中');location.reload();}else{alert(ret.msg||'保存失败');}}catch(e){alert('保存失败');}};
  xhr.send(params);
};
document.getElementById('exitBtn').onclick=()=>{fetch('/exitap').then(()=>{alert('退出配网，重连WIFI');location.reload();});};
loadCfg();
</script>
</body>
</html>
)HTML";

const char* htmlControl = R"HTML(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>2通道手动控制</title>
<style>
:root{--c-bg:#F4F6FA;--c-panel:#FFFFFF;--c-line:#E3E7EE;--c-line-strong:#CDD4E0;--c-text-1:#18202F;--c-text-2:#5B6577;--c-text-3:#929CAD;--c-primary-900:#B30008;--c-primary-800:#96000A;--c-primary-600:#E01B1B;--c-primary-tint-05:#FDF2F2;--c-success:#0F766E;--c-error:#BE123C;--c-fill-soft:#F5F7FA;--c-fill-soft-2:#EAEDF3;--g1-bar:linear-gradient(90deg,#B30008 0%,#E01B1B 100%);--r-card:14px;--r-btn:7px;--ease:cubic-bezier(.2,.8,.2,1)}
*{box-sizing:border-box;margin:0;padding:0;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif}
body{background:radial-gradient(900px 420px at 12% -8%,rgba(225,29,72,.10),transparent 60%),radial-gradient(760px 380px at 92% 4%,rgba(15,118,110,.10),transparent 62%),var(--c-bg);background-attachment:fixed;min-height:100vh;padding:18px 14px 40px;color:var(--c-text-2)}
.card{max-width:520px;margin:0 auto;background:var(--c-panel);border:1px solid var(--c-line);border-radius:var(--r-card);box-shadow:0 2px 6px rgba(20,28,44,.04);overflow:hidden}
.card-bar{height:4px;background:var(--g1-bar);opacity:.92}
.card-bd{padding:20px}
h2{font-size:20px;font-weight:700;color:var(--c-text-1);text-align:center;letter-spacing:.2px;margin-bottom:4px}
.sub{text-align:center;font-size:12px;color:var(--c-text-3);margin-bottom:16px;line-height:1.7}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:9px;margin:14px 0}
.ch-btn{padding:18px 6px;border:1px solid var(--c-line);border-radius:9px;font-size:14px;font-weight:600;color:var(--c-text-2);background:#fff;cursor:pointer;white-space:normal;line-height:1.35;text-align:center;transition:background .2s var(--ease),border-color .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.ch-btn:hover{border-color:var(--c-line-strong);box-shadow:0 2px 6px rgba(20,28,44,.06)}
.ch-btn .road{display:block;font-size:11px;color:var(--c-text-3);font-weight:400;margin-bottom:3px;letter-spacing:.5px}
.ch-btn.on{background:#4C8DF6;color:#fff;border-color:#4C8DF6;box-shadow:0 2px 6px rgba(76,141,246,.26)}
.ch-btn.on .road{color:rgba(255,255,255,.85)}
.ch-btn.on:hover{background:#3D7DE0}
.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:9px;margin-top:9px}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;height:38px;padding:0 14px;border:1px solid transparent;border-radius:var(--r-btn);font-family:inherit;font-size:13px;font-weight:600;color:#fff;background:var(--c-primary-900);cursor:pointer;transition:background .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.btn:hover{transform:translateY(-1px)}
.btn--success{background:var(--c-success)}.btn--success:hover{box-shadow:0 4px 12px rgba(15,118,110,.24)}
.btn--danger{background:var(--c-error)}.btn--danger:hover{box-shadow:0 4px 12px rgba(190,18,60,.26)}
.btn--secondary{background:#fff;color:var(--c-text-1);border-color:var(--c-line);box-shadow:0 1px 2px rgba(20,28,44,.04)}
.btn--secondary:hover{background:var(--c-fill-soft);border-color:var(--c-line-strong);transform:none}
.foot{text-align:center;margin-top:16px;color:var(--c-text-3);font-size:12px}
</style>
</head>
<body>
<div class="card">
  <div class="card-bar"></div>
  <div class="card-bd">
    <h2>2通道手动控制</h2>
    <div class="sub">点击通道切换开/关，操作后即时刷新状态</div>
    <div class="grid" id="grid"></div>
    <div class="btn-row">
      <button class="btn btn--success" onclick="allOn()">全部打开</button>
      <button class="btn btn--danger" onclick="allOff()">全部关闭</button>
    </div>
    <div class="btn-row">
      <button class="btn btn--secondary" onclick="location.href='/rename'">修改名称</button>
      <button class="btn btn--secondary" onclick="location.href='/'">返回配网页</button>
    </div>
  </div>
</div>
<script>
let cur=[];
function refresh(){
  fetch('/getstate').then(r=>r.json()).then(d=>{
    cur=d;const g=document.getElementById('grid');g.innerHTML='';
    for(let i=0;i<2;i++){
      const ch=i+1;const b=document.createElement('button');
      b.className='ch-btn'+(d[i].state?' on':'');
      b.innerHTML='<span class="road">通道 '+ch+'</span>'+d[i].name+'<br>'+(d[i].state?'开':'关');
      b.onclick=()=>setCh(ch,!d[i].state);
      g.appendChild(b);
    }
  }).catch(e=>{console.log('刷新失败',e);});
}
function setCh(ch,st){fetch('/set?ch='+ch+'&st='+(st?1:0)).then(refresh).catch(()=>refresh());}
function allOn(){fetch('/all?st=1').then(refresh).catch(()=>refresh());}
function allOff(){fetch('/all?st=0').then(refresh).catch(()=>refresh());}
refresh();
setInterval(refresh,2000);
</script>
</body>
</html>
)HTML";

const char* htmlRename = R"HTML(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0">
<meta http-equiv="Cache-Control" content="no-cache, no-store, must-revalidate">
<title>修改通道名称</title>
<style>
:root{--c-bg:#F4F6FA;--c-panel:#FFFFFF;--c-line:#E3E7EE;--c-line-strong:#CDD4E0;--c-text-1:#18202F;--c-text-2:#5B6577;--c-text-3:#929CAD;--c-primary-900:#B30008;--c-primary-800:#96000A;--c-primary-600:#E01B1B;--c-fill-soft:#F5F7FA;--c-fill-soft-2:#EAEDF3;--g1-bar:linear-gradient(90deg,#B30008 0%,#E01B1B 100%);--r-card:14px;--r-btn:7px;--r-ctl:8px;--ease:cubic-bezier(.2,.8,.2,1)}
*{box-sizing:border-box;margin:0;padding:0;font-family:"Microsoft YaHei","PingFang SC",system-ui,sans-serif}
body{background:radial-gradient(900px 420px at 12% -8%,rgba(225,29,72,.10),transparent 60%),radial-gradient(760px 380px at 92% 4%,rgba(15,118,110,.10),transparent 62%),var(--c-bg);background-attachment:fixed;min-height:100vh;padding:18px 14px 40px;color:var(--c-text-2)}
.card{max-width:520px;margin:0 auto;background:var(--c-panel);border:1px solid var(--c-line);border-radius:var(--r-card);box-shadow:0 2px 6px rgba(20,28,44,.04);overflow:hidden}
.card-bar{height:4px;background:var(--g1-bar);opacity:.92}
.card-bd{padding:20px}
h2{font-size:20px;font-weight:700;color:var(--c-text-1);text-align:center;letter-spacing:.2px;margin-bottom:4px}
.sub{text-align:center;font-size:12px;color:var(--c-text-3);margin-bottom:16px;line-height:1.7}
.form-box{display:grid;grid-template-columns:1fr 1fr;gap:9px}
.field{display:flex;flex-direction:column;gap:4px}
.field-lb{font-size:11px;color:var(--c-text-3);font-weight:600}
input{width:100%;height:34px;padding:0 10px;border:1px solid var(--c-line);border-radius:var(--r-ctl);background:#fff;font-size:13px;color:var(--c-text-1);transition:border-color .2s var(--ease),box-shadow .2s var(--ease)}
input::placeholder{color:var(--c-text-3)}
input:hover{border-color:var(--c-line-strong)}
input:focus{outline:none;border-color:var(--c-primary-900);box-shadow:0 0 0 3px rgba(224,27,27,.14)}
.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;height:40px;width:100%;padding:0 14px;border:1px solid transparent;border-radius:var(--r-btn);font-family:inherit;font-size:14px;font-weight:600;color:#fff;background:var(--c-primary-900);cursor:pointer;transition:background .2s var(--ease),box-shadow .2s var(--ease),transform .2s var(--ease)}
.btn:hover{background:var(--c-primary-600);box-shadow:0 4px 12px rgba(179,0,8,.28);transform:translateY(-1px)}
.btn:active{background:var(--c-primary-800);transform:translateY(0)}
.btn--secondary{background:#fff;color:var(--c-text-1);border-color:var(--c-line);box-shadow:0 1px 2px rgba(20,28,44,.04)}
.btn--secondary:hover{background:var(--c-fill-soft);border-color:var(--c-line-strong);transform:none}
.btn--success{background:#0F766E}
.btn--success:hover{background:#0F766E;box-shadow:0 4px 12px rgba(15,118,110,.24)}
.btn--danger{background:#BE123C}
.btn--danger:hover{background:#BE123C;box-shadow:0 4px 12px rgba(190,18,60,.26)}
.btn-row{display:grid;grid-template-columns:1fr 1fr;gap:9px;margin-top:16px}
</style>
</head>
<body>
<div class="card">
  <div class="card-bar"></div>
  <div class="card-bd">
    <h2>修改通道名称</h2>
    <div class="sub">自定义 2 路通道名称，留空将恢复默认名称<br>「恢复默认」只把名称填回第一路~第二路，需再点保存才写入设备</div>
    <div class="form-box" id="formBox"></div>
    <div class="btn-row">
      <button class="btn btn--success" onclick="saveAll()">保存名称</button>
      <button class="btn btn--danger" onclick="resetNames()">恢复默认</button>
    </div>
    <div class="btn-row" style="margin-top:9px">
      <button class="btn btn--secondary" onclick="location.href='/control'">返回控制页</button>
      <button class="btn btn--secondary" onclick="location.href='/'">返回配网页</button>
    </div>
  </div>
</div>
<script>
const DEF_NAMES=['第一路','第二路'];
function resetNames(){
  for(let i=0;i<2;i++){const el=document.getElementById('n'+i);if(el)el.value=DEF_NAMES[i];}
}
function load(){
  fetch('/getstate').then(r=>r.json()).then(d=>{
    const box=document.getElementById('formBox');box.innerHTML='';
    for(let i=0;i<2;i++){
      const div=document.createElement('div');div.className='field';
      div.innerHTML='<label class="field-lb">通道 '+(i+1)+'</label><input type="text" id="n'+i+'" maxlength="20">';
      box.appendChild(div);
      document.getElementById('n'+i).value=d[i].name;
    }
  });
}
function saveAll(){
  let arr=[];
  for(let i=0;i<2;i++){arr.push(document.getElementById('n'+i).value.trim());}
  const fd=new FormData();fd.append('json',JSON.stringify(arr));
  const xhr=new XMLHttpRequest();xhr.open('POST','/savename',true);
  xhr.onload=function(){try{const ret=JSON.parse(xhr.responseText);if(ret.ok){alert('保存成功');location.href='/control';}else{alert('保存失败');}}catch(e){alert('保存失败');}};
  xhr.send(fd);
}
load();
</script>
</body>
</html>
)HTML";

/* ========================= Web 请求处理 ========================= */

void sendNoCache(const String& type, const String& body) {
    webServer.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
    webServer.sendHeader("Pragma", "no-cache");
    webServer.sendHeader("Expires", "0");
    webServer.send(200, type, body);
}

void handleRoot()         { sendNoCache("text/html", htmlConfig); }
void handleControlPage()  { sendNoCache("text/html", htmlControl); }
void handleRenamePage()   { sendNoCache("text/html", htmlRename); }

void handleGetConfig()
{
    DynamicJsonDocument doc(512);
    doc["boardId"]   = boardSuffix;
    doc["ssid"]      = cfg_wifi_ssid;
    doc["wifiRetry"] = cfg_wifi_retry;
    doc["hasPwd"]    = (cfg_wifi_pwd.length() > 0);
    doc["hasToken"]  = (cfg_mcp_token.length() > 0);
    String out; serializeJson(doc, out);
    sendNoCache("application/json", out);
}

void handleExitAP()
{
    webServer.send(200, "text/plain", "ok");
    triggerSTA = true;
    staDelayTimer = millis();
}

void handleSave()
{
    String boardId  = webServer.arg("boardId");
    String ssid     = webServer.arg("ssid");
    String pwd      = webServer.arg("pwd");
    String token    = webServer.arg("token");
    String retryStr = webServer.arg("wifiRetry");
    token.trim();
    if(token.startsWith("wss://"))
    {
        int q = token.indexOf("token=");
        if(q > 0) token = token.substring(q + 6);
    }
    int retry = retryStr.toInt();
    if(retry < 0) retry = 0; if(retry > 20) retry = 20;

    boardSuffix     = boardId;
    cfg_wifi_ssid   = ssid;
    if(pwd.length() > 0)   cfg_wifi_pwd  = pwd;
    if(token.length() > 0) cfg_mcp_token = token;
    cfg_wifi_retry  = (uint8_t)retry;
    saveConfig();

    webServer.send(200, "application/json", "{\"ok\":true}");
    delay(600);
    LittleFS.end();
    ESP.restart();
}

void handleSaveName()
{
    Serial.println("收到改名请求");
    String body = webServer.arg("json");
    DynamicJsonDocument doc(512);
    DeserializationError err = deserializeJson(doc, body);
    if(err) {
        Serial.print("JSON解析失败:"); Serial.println(err.c_str());
        webServer.send(200, "application/json", "{\"ok\":false}");
        return;
    }
    for(int i = 0; i < 2; i++){
        String n = doc[i] | "";
        n.trim();
        if(n.length() == 0) n = defaultChName[i];
        chName[i] = n;
    }
    saveNames();
    webServer.send(200, "application/json", "{\"ok\":true}");
    Serial.println("2路名称保存完成");
}

void handleSetCh()
{
    int ch = webServer.arg("ch").toInt();
    int st = webServer.arg("st").toInt();
    setCh(ch, st == 1);
    webServer.send(200, "text/plain", "ok");
}

void handleAll()
{
    int st = webServer.arg("st").toInt();
    if(st == 1) allChOn(); else allChOff();
    webServer.send(200, "text/plain", "ok");
}

void handleGetState()
{
    DynamicJsonDocument doc(512);
    JsonArray arr = doc.to<JsonArray>();
    for(int i = 0; i < 2; i++){
        JsonObject o = arr.createNestedObject();
        o["road"] = i + 1;
        o["name"] = chName[i];
        o["state"] = chState[i];
    }
    String out; serializeJson(doc, out);
    sendNoCache("application/json", out);
}

void handleScan()
{
    if(!isAPMode) {
        webServer.send(200, "application/json", "{\"ok\":false,\"msg\":\"STA模式无需扫描\"}");
        return;
    }
    scanReady = false; scanCount = 0; scanRunning = false;
    WiFi.scanDelete();
    int8_t ret = WiFi.scanNetworks(true, true);
    scanRunning = (ret == WIFI_SCAN_RUNNING);
    Serial.print("启动异步扫描:"); Serial.println(scanRunning ? "进行中" : "失败");
    webServer.send(200, "application/json", scanRunning ? "{\"ok\":true}" : "{\"ok\":false}");
}

void handleScanResult()
{
    DynamicJsonDocument doc(512);
    doc["ready"] = scanReady;
    doc["count"] = scanCount;
    JsonArray arr = doc.createNestedArray("list");
    for(uint8_t i = 0; i < scanCount; i++){
        JsonObject o = arr.createNestedObject();
        o["ssid"] = scanSsids[i];
        o["rssi"] = scanRssis[i];
        o["enc"]  = (scanEncs[i] != WIFI_AUTH_OPEN);
    }
    String out; serializeJson(doc, out);
    sendNoCache("application/json", out);
}

void handleNotFound()
{
    if(isAPMode) {
        webServer.sendHeader("Location", String("http://") + WiFi.softAPIP().toString(), true);
        webServer.sendHeader("Connection", "close");
        webServer.sendHeader("Cache-Control", "no-cache");
        webServer.send(302, "text/plain", "");
        webServer.client().stop();
    } else {
        webServer.send(404, "text/plain", "Not Found");
    }
}

/* ========================= Web 路由 ========================= */

void registerWebRoutes()
{
    webServer.on("/", handleRoot);
    webServer.on("/getconfig", handleGetConfig);
    webServer.on("/control", handleControlPage);
    webServer.on("/rename", handleRenamePage);
    webServer.on("/exitap", handleExitAP);
    webServer.on("/save", HTTP_POST, handleSave);
    webServer.on("/savename", HTTP_POST, handleSaveName);
    webServer.on("/set", handleSetCh);
    webServer.on("/all", handleAll);
    webServer.on("/getstate", handleGetState);
    webServer.on("/scan", handleScan);
    webServer.on("/scanresult", handleScanResult);
    webServer.onNotFound(handleNotFound);
}

void stopNetworkServices()
{
    webServer.stop();
    dnsServer.stop();
}

/* ========================= WiFi 连接 ========================= */

void onWifiConnected()
{
    Serial.println("WiFi成功：" + WiFi.localIP().toString());
    wifiFailCount = 0;
    wifiConnecting = false;
    stopNetworkServices();
    webServer.begin();
    mcpBegin();
}

bool connectWifiWithRetry()
{
    if(cfg_wifi_ssid.length() == 0 || cfg_mcp_token.length() == 0) {
        startAP();
        return false;
    }
    uint8_t attempt = 0;
    while(true) {
        if(digitalRead(KEY_CLR) == LOW) {
            unsigned long hold = millis();
            while(digitalRead(KEY_CLR) == LOW && millis() - hold < keyHoldTime) delay(50);
            if(digitalRead(KEY_CLR) == LOW) {
                Serial.println("长按IO0，强制进入配网");
                startAP();
                return false;
            }
        }
        attempt++;
        Serial.print("WiFi 连接尝试 "); Serial.print(attempt);
        if(cfg_wifi_retry > 0) { Serial.print("/"); Serial.print(cfg_wifi_retry); }
        Serial.println();
        stopNetworkServices();
        WiFi.disconnect();
        WiFi.mode(WIFI_STA);
        isAPMode = false;
        WiFi.begin(cfg_wifi_ssid.c_str(), cfg_wifi_pwd.c_str());
        uint32_t t = millis();
        while(millis() - t < wifiConnectTimeout) {
            if(WiFi.status() == WL_CONNECTED) {
                onWifiConnected();
                return true;
            }
            delay(300);
        }
        Serial.print("本次连接超时，WiFi状态码="); Serial.println((int)WiFi.status());
        if(cfg_wifi_retry == 0) {
            delay(500);
            continue;
        }
        if(attempt >= cfg_wifi_retry) {
            Serial.println("达到最大重试次数，切 AP 兜底");
            startAP();
            return false;
        }
        delay(500);
    }
}

void handleWifiRuntime()
{
    if(isAPMode) return;
    if(WiFi.status() == WL_CONNECTED) {
        wifiFailCount = 0;
        wifiConnecting = false;
        return;
    }
    if(!wifiConnecting) {
        if(millis() - wifiReconnTimer > wifiReconnInterval) {
            wifiConnecting = true;
            wifiConnectStart = millis();
            wifiFailCount++;
            Serial.print("WiFi 断开，重连尝试 "); Serial.print(wifiFailCount);
            if(cfg_wifi_retry > 0) { Serial.print("/"); Serial.print(cfg_wifi_retry); }
            Serial.println();
            WiFi.disconnect();
            WiFi.begin(cfg_wifi_ssid.c_str(), cfg_wifi_pwd.c_str());
        }
        return;
    }
    if(WiFi.status() == WL_CONNECTED) {
        onWifiConnected();
        return;
    }
    if(millis() - wifiConnectStart > wifiConnectTimeout) {
        Serial.print("重连超时，WiFi状态码="); Serial.println((int)WiFi.status());
        wifiConnecting = false;
        wifiReconnTimer = millis();
        if(cfg_wifi_retry > 0 && wifiFailCount >= cfg_wifi_retry) {
            Serial.println("运行期重连耗尽，切 AP 兜底");
            startAP();
        }
    }
}

void ensureMcpConnected()
{
    if(isAPMode) return;
    if(WiFi.status() != WL_CONNECTED) return;
    if(mcpOnline) return;
    if(millis() - mcpLastBegin < mcpRebeginInterval) return;
    Serial.println("MCP 离线，重新连接");
    mcpBegin();
}

void processScan()
{
    if(!scanRunning) return;
    int8_t done = WiFi.scanComplete();
    if(done == WIFI_SCAN_RUNNING) return;
    if(done > 0) {
        scanCount = (uint8_t)(done > MAX_SCAN ? MAX_SCAN : done);
        for(uint8_t i = 0; i < scanCount; i++){
            scanSsids[i] = WiFi.SSID(i);
            scanRssis[i] = WiFi.RSSI(i);
            scanEncs[i]  = WiFi.encryptionType(i);
        }
        scanReady = true;
        Serial.print("扫描完成，共 "); Serial.print(scanCount); Serial.println(" 个");
    } else {
        scanCount = 0; scanReady = true;
        Serial.println("扫描完成，无结果");
    }
    scanRunning = false;
    WiFi.scanDelete();
}

/* ========================= AP 配网 ========================= */

void startAP()
{
    if(isAPMode) return;        // 已在配网模式：不再重复关/开热点，避免热点闪断导致页面掉线
    Serial.println("===== 进入配网模式 =====");
    stopNetworkServices();
    flashLedQuick();
    WiFi.disconnect();
    WiFi.mode(WIFI_AP_STA);
    apSSID = "XiaoZhi-2Relay-" + getMacSuffix();
    bool apOk = WiFi.softAP(apSSID.c_str());
    if(!apOk) {
        Serial.println("softAP 启动失败，500ms 后重试");
        delay(500);
        apOk = WiFi.softAP(apSSID.c_str());
    }
    Serial.print("softAP 启动"); Serial.println(apOk ? "成功" : "失败");
    isAPMode = true;
    mcpOnline = false;
    mcpToolsRegistered = false;
    wifiConnecting = false;
    wifiFailCount = 0;
    scanRunning = false; scanReady = false; scanCount = 0;
    Serial.print("AP SSID："); Serial.println(apSSID);
    Serial.print("AP IP："); Serial.println(WiFi.softAPIP().toString());
    dnsServer.start(53, "*", WiFi.softAPIP());
    webServer.begin();
}

void factoryReset()
{
    Serial.println("长按IO0 10秒，恢复出厂设置");
    cfg_wifi_ssid  = "";
    cfg_wifi_pwd   = "";
    cfg_mcp_token  = "";
    boardSuffix    = "01";
    cfg_wifi_retry = 0;
    saveConfig();
    for(int i = 0; i < 2; i++) chName[i] = defaultChName[i];
    saveNames();
    flashLedQuick();
    delay(300);
    LittleFS.end();
    ESP.restart();
}

/* ========================= 物理按钮检测（带防抖和锁定） ========================= */

void checkPhysicalButtons()
{
    for(int i = 0; i < 2; i++){
        bool raw = (digitalRead(btnPin[i]) == LOW);   // 原始读数：true=按下
        if(raw != btnLastRead[i]){
            btnLastRead[i] = raw;
            btnChangeMs[i] = millis();
        }
        if(millis() - btnChangeMs[i] < btnDebounceMs) continue;   // 抖动期内不判定
        if(raw && btnReleased[i]){            // 稳定地按下（松开→按下）
            btnReleased[i] = false;
            setCh(i + 1, !chState[i]);
        } else if(!raw && !btnReleased[i]){   // 稳定地松开
            btnReleased[i] = true;
        }
    }
}

/* ========================= setup / loop ========================= */

void setup()
{
    Serial.begin(115200);
    Serial.println("----------------------------------------");
    Serial.println("2路继电器 MCP外设 " FIRMWARE_VERSION "｜LittleFS + WiFi重试兜底 + 物理按键 + SandColor UI");
    Serial.println("----------------------------------------");
    Serial.println("引脚: ch1=25 ch2=26 LED=2 KEY_CLR=0 key1=19 key2=18");

    pinMode(KEY_CLR, INPUT_PULLUP);
    pinMode(key1, INPUT_PULLUP);
    pinMode(key2, INPUT_PULLUP);

    if(!LittleFS.begin(true)) {
        Serial.println("LittleFS 挂载失败，已尝试格式化");
    } else {
        Serial.println("LittleFS 挂载成功");
    }
    loadConfig();
    loadNames();

    for(int i = 0; i < 2; i++)
    {
        pinMode(chPin[i], OUTPUT);
        digitalWrite(chPin[i], CH_OFF);
    }
    pinMode(LED, OUTPUT);
    digitalWrite(LED, LED_OFF);

    registerWebRoutes();

    WiFi.persistent(false);
    WiFi.setAutoReconnect(false);

    if(cfg_wifi_ssid.length() > 0 && cfg_mcp_token.length() > 0)
    {
        connectWifiWithRetry();
    } else {
        startAP();
    }
}

void loop()
{
    // 物理按钮切换
    checkPhysicalButtons();

    // 语音指令延时切 AP
    if(triggerAP)
    {
        if(millis() - apDelayTimer > apDelayMs)
        {
            triggerAP = false;
            apDelayTimer = 0;
            Serial.println("延时到，切换AP配网");
            startAP();
        }
    }

    // 退出配网页：延时切回 STA
    if(triggerSTA)
    {
        if(millis() - staDelayTimer > 300)
        {
            triggerSTA = false;
            Serial.println("退出配网，切回 STA");
            connectWifiWithRetry();
        }
    }

    // 长按 IO0 两秒进配网，长按十秒恢复出厂设置
    // keyArmed：开机后必须先见到一次松开（HIGH）才允许计时，防止 GPIO0 被外部电路持续拉低导致误恢复出厂
    static bool keyArmed = false;
    if(digitalRead(KEY_CLR) == HIGH)
    {
        keyArmed = true;
        keyPressStart = 0;
        clearingFlag = false;
        factoryFlag = false;
    }
    else if(keyArmed)
    {
        if(keyPressStart == 0) keyPressStart = millis();
        unsigned long heldMs = millis() - keyPressStart;
        if(heldMs >= factoryHoldTime && !factoryFlag)
        {
            factoryFlag = true;
            factoryReset();
        }
        if(heldMs >= keyHoldTime && !clearingFlag)
        {
            clearingFlag = true;
            Serial.println("长按IO0，进入配网");
            startAP();
        }
    }

    if(isAPMode)
    {
        processScan();
        dnsServer.processNextRequest();
        webServer.handleClient();
    } else {
        handleWifiRuntime();
        ensureMcpConnected();
        mcpClient.loop();
        webServer.handleClient();
    }

    // LED：STA 模式下 MCP 在线常亮；AP 配网模式或 MCP 离线时慢闪
    if(!isAPMode && mcpOnline)
    {
        digitalWrite(LED, LED_ON);
    } else {
        if(millis() - ledTimer > blinkInterval)
        {
            ledTimer = millis();
            static bool ledState = false;
            ledState = !ledState;
            digitalWrite(LED, ledState);
        }
    }
}
