// PARATAP_LowResCam4x4 firmware v0.2.0
// 4x4 phototransistor array + CD74HC4067 mux scan, dark/flat calibration
// (NVS), background capture, WebSocket delivery with a Canvas UI.
//
// Hardware (see design/firmware-design.md):
//   SIG (mux common) -> GPIO4 (ADC1), 220pF to GND, 1Mohm pull-down
//   S0..S3           -> GPIO5..8 (S0 = LSB)
//   EN (E)           -> GPIO9, 10kohm pull-up (all channels off at boot)
//   Mux supply: 3.3V only.
//
// Wi-Fi credentials come from src/secrets.h (gitignored). Without it, or
// when connection fails, the device starts its own AP "cam4-setup".

#include <Arduino.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFi.h>

#if __has_include("secrets.h")
#include "secrets.h"
#define HAVE_SECRETS 1
#else
#define HAVE_SECRETS 0
#endif

namespace {

constexpr const char* kFwVersion = "0.2.0";
constexpr uint8_t kPinSig = 4;
constexpr uint8_t kPinS[4] = {5, 6, 7, 8};
constexpr uint8_t kPinEn = 9;
constexpr uint32_t kSettleUs = 15;
constexpr uint32_t kSatMv = 2900;

// Integration: 50ms (20fps) default, 100ms (10fps) for PWM lighting.
// Sub-scan slot is kept at ~1.667ms; sub-scan count scales with period.
uint32_t framePeriodUs = 50000;
uint32_t subScans = 30;

float darkCal[16] = {0};
float flatCal[16] = {0};
bool haveCal = false;
float background[16] = {0};
bool haveBg = false;
bool diffMode = false;

uint32_t frameCount = 0;
uint32_t lastDiagMs = 0;
uint32_t adcReadUsMax = 0;
uint32_t subScanUsMax = 0;

// Commands from the async_tcp task are handed to loop() via flags.
volatile int pendingCmd = 0;  // 1=dark 2=flat 3=bg 4=mode 5=integ50 6=integ100

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");
Preferences prefs;

void selectChannel(uint8_t ch) {
  for (int i = 0; i < 4; i++) digitalWrite(kPinS[i], (ch >> i) & 1);
}

void subScan(uint32_t sum[16]) {
  const uint32_t t0 = micros();
  for (uint8_t ch = 0; ch < 16; ch++) {
    selectChannel(ch);
    (void)analogRead(kPinSig);  // dummy read
    delayMicroseconds(kSettleUs);
    const uint32_t r0 = micros();
    const int32_t mv = analogReadMilliVolts(kPinSig);
    const uint32_t readUs = micros() - r0;
    if (readUs > adcReadUsMax) adcReadUsMax = readUs;
    sum[ch] += (mv > 0) ? static_cast<uint32_t>(mv) : 0;
  }
  const uint32_t scanUs = micros() - t0;
  if (scanUs > subScanUsMax) subScanUsMax = scanUs;
}

// Capture one integrated frame of raw mV averages.
void captureFrame(float out[16]) {
  const uint32_t frameStart = micros();
  uint32_t sum[16] = {0};
  const uint32_t subPeriodUs = framePeriodUs / subScans;
  for (uint32_t s = 0; s < subScans; s++) {
    const uint32_t target = frameStart + s * subPeriodUs;
    while (static_cast<int32_t>(micros() - target) < 0) {
    }
    subScan(sum);
  }
  for (int i = 0; i < 16; i++) out[i] = sum[i] / static_cast<float>(subScans);
  while (static_cast<int32_t>(micros() - frameStart) <
         static_cast<int32_t>(framePeriodUs)) {
  }
}

// Average N frames for calibration capture.
void captureAveraged(float out[16], int frames) {
  float acc[16] = {0};
  float f[16];
  for (int n = 0; n < frames; n++) {
    captureFrame(f);
    for (int i = 0; i < 16; i++) acc[i] += f[i];
  }
  for (int i = 0; i < 16; i++) out[i] = acc[i] / frames;
}

bool saveCal() {
  prefs.begin("cam4cal", false);
  prefs.putUChar("ver", 1);
  const size_t d = prefs.putBytes("dark", darkCal, sizeof(darkCal));
  const size_t f = prefs.putBytes("flat", flatCal, sizeof(flatCal));
  prefs.end();
  const bool ok = (d == sizeof(darkCal) && f == sizeof(flatCal));
  Serial.printf("# cal save %s (dark=%u flat=%u bytes)\n", ok ? "ok" : "FAIL",
                (unsigned)d, (unsigned)f);
  return ok;
}

bool loadCal() {
  prefs.begin("cam4cal", true);
  const bool ok = prefs.getBytesLength("dark") == sizeof(darkCal) &&
                  prefs.getBytesLength("flat") == sizeof(flatCal);
  if (ok) {
    prefs.getBytes("dark", darkCal, sizeof(darkCal));
    prefs.getBytes("flat", flatCal, sizeof(flatCal));
  }
  prefs.end();
  Serial.printf("# cal load %s\n", ok ? "ok" : "none");
  return ok;
}

void applyCommand(int cmd) {
  float cap[16];
  switch (cmd) {
    case 1:
      captureAveraged(cap, 20);
      memcpy(darkCal, cap, sizeof(cap));
      if (haveCal || flatCal[0] > 0) haveCal = saveCal();
      Serial.println("# dark captured");
      break;
    case 2:
      captureAveraged(cap, 20);
      memcpy(flatCal, cap, sizeof(cap));
      haveCal = saveCal();
      Serial.println("# flat captured");
      break;
    case 3: {
      float raw[16];
      captureAveraged(raw, 10);
      // Store background in corrected space.
      float flatAvg = 0;
      for (int i = 0; i < 16; i++) flatAvg += flatCal[i] - darkCal[i];
      flatAvg /= 16;
      for (int i = 0; i < 16; i++) {
        const float denom = flatCal[i] - darkCal[i];
        background[i] =
            (haveCal && denom > 1.0f)
                ? (raw[i] - darkCal[i]) / denom * flatAvg
                : raw[i];
      }
      haveBg = true;
      Serial.println("# background captured");
      break;
    }
    case 4:
      diffMode = !diffMode;
      Serial.printf("# mode %s\n", diffMode ? "diff" : "raw");
      break;
    case 5:
      framePeriodUs = 50000;
      subScans = 30;
      Serial.println("# integ 50ms");
      break;
    case 6:
      framePeriodUs = 100000;
      subScans = 60;
      Serial.println("# integ 100ms");
      break;
    default:
      break;
  }
}

void onWsEvent(AsyncWebSocket* /*server*/, AsyncWebSocketClient* client,
               AwsEventType type, void* arg, uint8_t* data, size_t len) {
  if (type == WS_EVT_CONNECT) {
    Serial.printf("# ws client %u connected\n", (unsigned)client->id());
  } else if (type == WS_EVT_DISCONNECT) {
    Serial.printf("# ws client %u disconnected\n", (unsigned)client->id());
  } else if (type == WS_EVT_DATA) {
    AwsFrameInfo* info = static_cast<AwsFrameInfo*>(arg);
    if (!(info->final && info->index == 0 && info->len == len &&
          info->opcode == WS_TEXT)) {
      return;
    }
    const String msg(reinterpret_cast<const char*>(data), len);
    if (msg == "dark") pendingCmd = 1;
    else if (msg == "flat") pendingCmd = 2;
    else if (msg == "bg") pendingCmd = 3;
    else if (msg == "mode") pendingCmd = 4;
    else if (msg == "integ50") pendingCmd = 5;
    else if (msg == "integ100") pendingCmd = 6;
  }
}

const char kIndexHtml[] PROGMEM = R"HTML(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>LowResCam4x4</title>
<style>body{font-family:sans-serif;background:#111;color:#eee;text-align:center}
canvas{image-rendering:pixelated;border:1px solid #555}
button{margin:4px;padding:8px 14px;font-size:15px}</style></head><body>
<h2>LowResCam4x4</h2>
<canvas id="c" width="320" height="320"></canvas>
<div id="info">connecting...</div>
<div>
<button onclick="send('dark')">Dark</button>
<button onclick="send('flat')">Flat</button>
<button onclick="send('bg')">Background</button>
<button onclick="send('mode')">Raw/Diff</button>
<button onclick="send('integ50')">50ms</button>
<button onclick="send('integ100')">100ms</button>
</div>
<script>
const ctx=document.getElementById('c').getContext('2d');
const ws=new WebSocket('ws://'+location.host+'/ws');
function send(m){ws.send(m);}
ws.onmessage=e=>{
  const d=JSON.parse(e.data);
  const cell=80;
  for(let i=0;i<16;i++){
    const x=(i%4)*cell,y=Math.floor(i/4)*cell;
    let v=d.v[i];
    let g;
    if(d.mode==='diff'){g=Math.max(0,Math.min(255,128+v/4));}
    else{g=Math.max(0,Math.min(255,v/2900*255));}
    ctx.fillStyle=d.sat[i]?'#f00':`rgb(${g},${g},${g})`;
    ctx.fillRect(x,y,cell,cell);
    ctx.fillStyle=g>128?'#000':'#fff';
    ctx.font='13px monospace';
    ctx.fillText(Math.round(v),x+6,y+18);
  }
  document.getElementById('info').textContent=
    'frame '+d.t+' mode '+d.mode+' cal '+(d.cal?'yes':'no');
};
ws.onclose=()=>{document.getElementById('info').textContent='disconnected';};
</script></body></html>
)HTML";

void startNetwork() {
  bool connected = false;
#if HAVE_SECRETS
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("# wifi connecting");
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  connected = (WiFi.status() == WL_CONNECTED);
#endif
  if (connected) {
    Serial.printf("# wifi connected ip=%s rssi=%d\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    WiFi.mode(WIFI_AP);
    WiFi.softAP("cam4-setup");
    Serial.printf("# wifi AP mode ip=%s\n",
                  WiFi.softAPIP().toString().c_str());
  }
  if (MDNS.begin("cam4")) {
    MDNS.addService("http", "tcp", 80);
    Serial.println("# mdns cam4.local");
  } else {
    Serial.println("# mdns FAIL (use IP)");
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.printf("\nPARATAP_LowResCam4x4 fw %s build %s %s\n", kFwVersion,
                __DATE__, __TIME__);
  Serial.printf("chip=%s rev=%d flash=%u psram=%u\n", ESP.getChipModel(),
                ESP.getChipRevision(), (unsigned)ESP.getFlashChipSize(),
                (unsigned)ESP.getPsramSize());

  for (int i = 0; i < 4; i++) {
    pinMode(kPinS[i], OUTPUT);
    digitalWrite(kPinS[i], LOW);
  }
  pinMode(kPinEn, OUTPUT);
  digitalWrite(kPinEn, LOW);

  analogReadResolution(12);
  analogSetPinAttenuation(kPinSig, ADC_11db);
  (void)analogReadMilliVolts(kPinSig);

  haveCal = loadCal();
  startNetwork();

  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.on("/", HTTP_GET, [](AsyncWebServerRequest* request) {
    request->send(200, "text/html", kIndexHtml);
  });
  server.begin();
  Serial.println("# http server started");
}

void loop() {
  if (pendingCmd != 0) {
    const int cmd = pendingCmd;
    pendingCmd = 0;
    applyCommand(cmd);
  }

  float raw[16];
  captureFrame(raw);

  float flatAvg = 0;
  for (int i = 0; i < 16; i++) flatAvg += flatCal[i] - darkCal[i];
  flatAvg /= 16;

  float out[16];
  uint32_t satCount = 0;
  bool sat[16];
  for (int i = 0; i < 16; i++) {
    sat[i] = raw[i] >= kSatMv;
    if (sat[i]) satCount++;
    const float denom = flatCal[i] - darkCal[i];
    float corrected = (haveCal && denom > 1.0f)
                          ? (raw[i] - darkCal[i]) / denom * flatAvg
                          : raw[i];
    out[i] = (diffMode && haveBg) ? (corrected - background[i]) : corrected;
  }

  if (ws.count() > 0) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf),
                     "{\"t\":%lu,\"mode\":\"%s\",\"cal\":%s,\"v\":[",
                     frameCount, diffMode ? "diff" : "raw",
                     haveCal ? "true" : "false");
    for (int i = 0; i < 16; i++) {
      n += snprintf(buf + n, sizeof(buf) - n, "%s%.1f", i ? "," : "", out[i]);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "],\"sat\":[");
    for (int i = 0; i < 16; i++) {
      n += snprintf(buf + n, sizeof(buf) - n, "%s%d", i ? "," : "",
                    sat[i] ? 1 : 0);
    }
    n += snprintf(buf + n, sizeof(buf) - n, "]}");
    ws.textAll(buf, n);
  }

  frameCount++;
  const uint32_t nowMs = millis();
  if (nowMs - lastDiagMs >= 5000) {
    lastDiagMs = nowMs;
    ws.cleanupClients();
    Serial.printf(
        "# diag frames=%lu adc_read_us_max=%lu subscan_us_max=%lu "
        "budget_us=%lu sat=%lu ws_clients=%u heap_free=%u\n",
        frameCount, adcReadUsMax, subScanUsMax, framePeriodUs / subScans,
        satCount, (unsigned)ws.count(), (unsigned)ESP.getFreeHeap());
    adcReadUsMax = 0;
    subScanUsMax = 0;
  }
}
