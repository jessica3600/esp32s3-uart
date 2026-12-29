#include <Arduino.h>
#include <USB.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <atomic>
#include <algorithm>
#include <inttypes.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "freertos/message_buffer.h"
#include "ByteHistory.h"
#include "WaveCapture.h"
#include "WebAssets.h"

#if ARDUINO_USB_MODE != 0 || ARDUINO_USB_CDC_ON_BOOT
#error Build with USBMode=default and CDCOnBoot=default; this sketch owns USB CDC.
#endif

constexpr int TARGET_RX_PIN = 17, TARGET_TX_PIN = 18, RGB_PIN = 48;
constexpr uint32_t DEFAULT_BAUD = 1500000;
constexpr size_t UART_RX_BYTES = 65536, UART_TX_BYTES = 8192, USB_RX_BYTES = 16384;
constexpr size_t HISTORY_BYTES = 6 * 1024 * 1024, WEB_BLOCK_BYTES = 16384;
constexpr uint32_t LED_ACTIVITY_MS = 300;
USBCDC USBSerial;
HardwareSerial TargetSerial(1);
WebServer server(80);
ByteHistory history;
WaveCapture wave;
SemaphoreHandle_t stateMutex;
MessageBufferHandle_t webInput;
std::atomic<uint32_t> requestedBaud{0}, uartErrors{0}, uartBreaks{0}, uartErrorMask{0}, usbDroppedBytes{0};
std::atomic<uint32_t> requestedWebBaud{0};
std::atomic<uint32_t> activeBaud{DEFAULT_BAUD}, actualBaud{0}, rxActivity{0}, txActivity{0};
std::atomic<bool> invalidLineCoding{false}, networkRequested{false}, captureActive{false};
uint64_t usbCursor = 0, toComputer = 0, toTarget = 0, usbLost = 0;
uint32_t pendingUSBBytes = 0, rxRate = 0, txRate = 0, webLastSeen = 0;
bool usingPSRAM = false;
char inputOwner[33]{};
uint32_t inputLeaseUntil = 0;
String networkSSID, networkPassword, controlLine;
bool discardControlLine = false;
// LED state is owned by the web task, including its status endpoint.
uint32_t ledColor = 0;
const char *ledMode = "starting";

class StateLock {
 public: StateLock() { xSemaphoreTake(stateMutex, portMAX_DELAY); }
 ~StateLock() { xSemaphoreGive(stateMutex); }
};
struct PendingBlock { uint8_t bytes[1024]; size_t size = 0, sent = 0; };
PendingBlock uartToUSB, usbToUART;
struct Metrics {
 uint64_t head, oldest, cursor, pc, tx, lost;
 size_t capacity; uint32_t pending, rxRate, txRate, lastWeb;
 bool webInput, ownsInput;
};

bool hasWebInputLocked() {
 if (inputOwner[0] && static_cast<int32_t>(millis() - inputLeaseUntil) >= 0) {
   inputOwner[0] = 0;
   xMessageBufferReset(webInput);
 }
 return inputOwner[0] != 0;
}
Metrics metrics(const String &client = String()) {
 StateLock lock;
 const bool owned = hasWebInputLocked();
 return {history.head(), history.oldest(), usbCursor, toComputer, toTarget, usbLost,
         history.capacity(), pendingUSBBytes, rxRate, txRate, webLastSeen, owned,
         owned && client.length() == 32 && client == inputOwner};
}
String number(uint64_t value) { char text[24]; snprintf(text, sizeof(text), "%" PRIu64, value); return String(text); }

void onCDC(void *, esp_event_base_t, int32_t event, void *eventData) {
 const auto *data = static_cast<arduino_usb_cdc_event_data_t *>(eventData);
 if (event == ARDUINO_USB_CDC_LINE_CODING_EVENT) {
  const auto &line = data->line_coding;
  if (line.bit_rate >= 1200 && line.bit_rate <= 3000000 && line.data_bits == 8 && line.parity == 0 && line.stop_bits == 0)
   requestedBaud.store(line.bit_rate);
  else invalidLineCoding.store(true);
 } else if (event == ARDUINO_USB_CDC_RX_OVERFLOW_EVENT) usbDroppedBytes.fetch_add(data->rx_overflow.dropped_bytes);
}
bool startTargetUART(uint32_t baud) {
 TargetSerial.setRxBufferSize(UART_RX_BYTES); TargetSerial.setTxBufferSize(UART_TX_BYTES);
 gpio_set_pull_mode(static_cast<gpio_num_t>(TARGET_RX_PIN), GPIO_PULLUP_ONLY);
 TargetSerial.begin(baud, SERIAL_8N1, TARGET_RX_PIN, TARGET_TX_PIN);
 gpio_set_pull_mode(static_cast<gpio_num_t>(TARGET_RX_PIN), GPIO_PULLUP_ONLY);
 TargetSerial.setRxFIFOFull(64); TargetSerial.setRxTimeout(1);
 TargetSerial.onReceiveError([](hardwareSerial_error_t error) {
  if (error == UART_BREAK_ERROR) uartBreaks.fetch_add(1);
  else if (error != UART_NO_ERROR) uartErrors.fetch_add(1);
  if (error != UART_NO_ERROR) uartErrorMask.fetch_or(1U << error);
 });
 actualBaud.store(TargetSerial.baudRate()); return actualBaud.load() != 0;
}
void printStatus() {
 const Metrics s = metrics();
 Serial.printf("BRIDGE OK version=2 baud=%lu actual=%lu rx=17 tx=18 usb=%u rx_bytes=%" PRIu64 " to_pc=%" PRIu64 " to_target=%" PRIu64 " uart_errors=%lu usb_dropped=%lu uart_breaks=%lu usb_lost=%" PRIu64 " history=%u psram=%u wifi=%u ip=%s\n",
  static_cast<unsigned long>(activeBaud.load()), static_cast<unsigned long>(actualBaud.load()), static_cast<unsigned>(bool(USBSerial)),
  s.head, s.pc, s.tx, static_cast<unsigned long>(uartErrors.load()), static_cast<unsigned long>(usbDroppedBytes.load()),
  static_cast<unsigned long>(uartBreaks.load()), s.lost, static_cast<unsigned>(s.capacity), static_cast<unsigned>(usingPSRAM),
  static_cast<unsigned>(WiFi.status() == WL_CONNECTED), WiFi.localIP().toString().c_str());
}
void selfTestUART() {
 if (captureActive.load()) { Serial.println("SELFTEST BUSY waveform capture"); return; }
 uartToUSB.size = uartToUSB.sent = usbToUART.size = usbToUART.sent = 0;
 { StateLock lock; usbCursor = history.head(); pendingUSBBytes = 0; }
 gpio_reset_pin(static_cast<gpio_num_t>(TARGET_TX_PIN));
 uart_set_loop_back(UART_NUM_1, true); uart_flush_input(UART_NUM_1);
 uint8_t pattern[4096], received[256]; bool okay = true; size_t checked = 0; const uint32_t started = millis();
 for (unsigned round = 0; round < 16 && okay; ++round) {
  for (size_t i = 0; i < sizeof(pattern); ++i) pattern[i] = (i * 73 + round * 11 + 19) & 255;
  if (TargetSerial.write(pattern, sizeof(pattern)) != sizeof(pattern)) { okay = false; break; }
  size_t offset = 0; const uint32_t deadline = millis() + 1000;
  while (offset < sizeof(pattern) && static_cast<int32_t>(millis() - deadline) < 0) {
   const size_t count = TargetSerial.read(received, std::min(sizeof(received), sizeof(pattern) - offset));
   for (size_t i = 0; i < count; ++i) if (received[i] != pattern[offset + i]) okay = false;
   offset += count; if (!count) delay(1);
  }
  checked += offset; if (offset != sizeof(pattern)) okay = false;
 }
 uart_set_loop_back(UART_NUM_1, false); TargetSerial.end(); okay &= startTargetUART(activeBaud.load());
 uint8_t scratch[64]; while (USBSerial.available() > 0) USBSerial.read(scratch, sizeof(scratch));
 Serial.printf("SELFTEST %s baud=%lu checked=%u expected=65536 elapsed_ms=%lu\n", okay ? "PASS" : "FAIL",
  static_cast<unsigned long>(activeBaud.load()), static_cast<unsigned>(checked), static_cast<unsigned long>(millis() - started));
 printStatus();
}
int hexDigit(char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
bool decodeHex(const String &text, uint8_t *result, size_t maximum, size_t &size) {
 if (text.length() % 2 || text.length() / 2 > maximum) return false;
 size = text.length() / 2;
 for (size_t i = 0; i < size; ++i) { const int a = hexDigit(text[2*i]), b = hexDigit(text[2*i+1]); if (a < 0 || b < 0) return false; result[i] = a * 16 + b; }
 return true;
}
void handleControl(String command) {
 command.trim(); if (!command.length()) return;
 if (command == "status" || command == "net-status") printStatus();
 else if (command == "selftest") selfTestUART();
 else if (command == "tail") { StateLock lock; usbCursor = history.head(); uartToUSB.size = uartToUSB.sent = 0; pendingUSBBytes = 0; Serial.println("USB cursor moved to current data"); }
 else if (command.startsWith("net-set ")) {
  const int split = command.indexOf(' ', 8); uint8_t ssid[33]{}, password[64]{}; size_t a = 0, b = 0;
  if (split < 0 || !decodeHex(command.substring(8, split), ssid, 32, a) || !a ||
      !decodeHex(command.substring(split + 1), password, 63, b) || b < 8 || memchr(ssid, 0, a) || memchr(password, 0, b)) {
   Serial.println("NET invalid configuration"); return;
  }
  Preferences prefs;
  if (!prefs.begin("uartbridge", false)) { Serial.println("NET storage unavailable"); return; }
  const bool saved = prefs.putString("ssid", reinterpret_cast<char *>(ssid)) && prefs.putString("password", reinterpret_cast<char *>(password)); prefs.end();
  if (!saved) { Serial.println("NET storage failed"); return; }
  { StateLock lock; networkSSID = reinterpret_cast<char *>(ssid); networkPassword = reinterpret_cast<char *>(password); }
  networkRequested.store(true); Serial.println("NET saved; connecting");
 } else if (command.startsWith("baud ")) {
  unsigned long baud; char extra;
  if (sscanf(command.c_str(), "baud %lu %c", &baud, &extra) == 1 && baud >= 1200 && baud <= 3000000) {
   activeBaud.store(baud); TargetSerial.updateBaudRate(baud); actualBaud.store(TargetSerial.baudRate()); printStatus();
  } else Serial.println("BRIDGE invalid baud");
 } else Serial.println("BRIDGE commands on COM@115200: status | baud N | selftest | tail | net-set SSID_HEX PASSWORD_HEX | net-status");
}

bool captureUART() {
 uint8_t bytes[1024]; const int available = TargetSerial.available(); if (available <= 0) return false;
 const size_t count = TargetSerial.read(bytes, std::min(sizeof(bytes), static_cast<size_t>(available)));
 if (count) { StateLock lock; history.append(bytes, count); rxActivity.store(millis()); }
 return count != 0;
}
bool forwardToUSB() {
 if (!USBSerial) return false;
 if (uartToUSB.sent == uartToUSB.size) {
  StateLock lock;
  const auto r = history.copy(usbCursor, uartToUSB.bytes, sizeof(uartToUSB.bytes));
  usbCursor = r.next; usbLost += r.lost; uartToUSB.size = r.size; uartToUSB.sent = 0; pendingUSBBytes = r.size;
 }
 const int room = USBSerial.availableForWrite();
 if (room <= 0 || uartToUSB.sent == uartToUSB.size) return false;
 const size_t written = USBSerial.write(uartToUSB.bytes + uartToUSB.sent, std::min(uartToUSB.size - uartToUSB.sent, static_cast<size_t>(room)));
 uartToUSB.sent += written;
 { StateLock lock; toComputer += written; pendingUSBBytes = uartToUSB.size - uartToUSB.sent; }
 return written != 0;
}
bool forwardToTarget() {
 bool web;
 { StateLock lock; web = hasWebInputLocked(); }
 if (usbToUART.sent == usbToUART.size) {
  usbToUART.sent = usbToUART.size = 0;
  const int available = USBSerial.available();
  if (available > 0) usbToUART.size = USBSerial.read(usbToUART.bytes, std::min(sizeof(usbToUART.bytes), static_cast<size_t>(available)));
  else if (web) { StateLock lock; usbToUART.size = xMessageBufferReceive(webInput, usbToUART.bytes, sizeof(usbToUART.bytes), 0); }
 }
 const int room = TargetSerial.availableForWrite();
 if (room <= 0 || usbToUART.sent == usbToUART.size) return false;
 const size_t written = TargetSerial.write(usbToUART.bytes + usbToUART.sent, std::min(usbToUART.size - usbToUART.sent, static_cast<size_t>(room)));
 usbToUART.sent += written;
 if (written) { StateLock lock; toTarget += written; txActivity.store(millis()); }
 return written != 0;
}
void bridgeTask(void *) {
 uint32_t lastIdleYield = millis();
 for (;;) {
  const uint32_t baud = requestedBaud.exchange(0);
  const uint32_t webBaud = requestedWebBaud.exchange(0);
  const uint32_t nextBaud = webBaud ? webBaud : baud;
  if (nextBaud && nextBaud != activeBaud.load()) { activeBaud.store(nextBaud); TargetSerial.updateBaudRate(nextBaud); actualBaud.store(TargetSerial.baudRate()); }
  if (invalidLineCoding.exchange(false)) Serial.println("BRIDGE ERROR use 8N1 and 1200..3000000 baud");
  for (unsigned pass = 0; pass < 32; ++pass) {
   bool progressed = captureUART(); progressed |= forwardToUSB(); progressed |= forwardToTarget(); if (!progressed) break;
  }
  while (Serial.available()) {
   const char c = Serial.read();
   if (c == '\r' || c == '\n') { if (!discardControlLine) handleControl(controlLine); controlLine = ""; discardControlLine = false; }
   else if (!discardControlLine) { if (controlLine.length() < 255) controlLine += c; else discardControlLine = true; }
  }
  // Even continuous traffic must let the core's idle task run (watchdog).
  if (millis() - lastIdleYield >= 5 || ((!USBSerial || uartToUSB.sent == uartToUSB.size) && usbToUART.sent == usbToUART.size && TargetSerial.available() == 0 && USBSerial.available() <= 0)) { vTaskDelay(1); lastIdleYield = millis(); }
  else taskYIELD();
 }
}

void responseHeaders() {
 server.sendHeader("Cache-Control", "no-store"); server.sendHeader("X-Content-Type-Options", "nosniff");
 server.sendHeader("Content-Security-Policy", "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; connect-src 'self'; img-src 'self' data:; object-src 'none'; frame-ancestors 'none'; base-uri 'none'");
}
bool noteWebClient() {
 responseHeaders();
 { StateLock lock; webLastSeen = millis(); }
 return true;
}
bool validClient(const String &client) {
 if (client.length() != 32) return false;
 for (char c : client) if (hexDigit(c) < 0) return false;
 return true;
}
bool ownInput() {
 const String client = server.header("X-Client-Id");
 StateLock lock;
 if (!validClient(client) || !hasWebInputLocked() || client != inputOwner) return false;
 inputLeaseUntil = millis() + 10000; return true;
}
bool unsignedNumber(const String &text, uint64_t &value) {
 if (!text.length() || text.length() > 20) return false;
 value = 0;
 for (char c : text) { if (c < '0' || c > '9' || value > (UINT64_MAX - (c-'0')) / 10) return false; value = value * 10 + c-'0'; }
 return true;
}
void configureRoutes() {
 const char *headers[] = {"X-Client-Id"}; server.collectHeaders(headers, 1);
 server.on("/", HTTP_GET, [] { responseHeaders(); server.send_P(200, "text/html; charset=utf-8", PAGE_HTML, sizeof(PAGE_HTML)-1); });
 server.on("/app.js", HTTP_GET, [] { responseHeaders(); server.send_P(200, "application/javascript", APP_JS, sizeof(APP_JS)-1); });
 server.on("/style.css", HTTP_GET, [] { responseHeaders(); server.send_P(200, "text/css", APP_CSS, sizeof(APP_CSS)-1); });
 server.on("/xterm.js", HTTP_GET, [] { responseHeaders(); server.send_P(200, "application/javascript", XTERM_JS, sizeof(XTERM_JS)-1); });
 server.on("/xterm.css", HTTP_GET, [] { responseHeaders(); server.send_P(200, "text/css", XTERM_CSS, sizeof(XTERM_CSS)-1); });
 server.on("/api/status", HTTP_GET, [] {
  if (!noteWebClient()) return;
  const String client = server.header("X-Client-Id");
  { StateLock lock; if (validClient(client) && hasWebInputLocked() && client == inputOwner) inputLeaseUntil = millis() + 10000; }
  const Metrics s = metrics(client); String body; body.reserve(900);
  body = "{\"version\":2,\"baud\":" + String(activeBaud.load()) + ",\"actual_baud\":" + String(actualBaud.load());
  body += ",\"head\":"+number(s.head)+",\"oldest\":"+number(s.oldest)+",\"capacity\":"+String(s.capacity);
  body += ",\"rx_bytes\":"+number(s.head)+",\"tx_bytes\":"+number(s.tx)+",\"usb_bytes\":"+number(s.pc);
  body += ",\"usb_backlog\":"+number(s.head-std::min(s.head,s.cursor)+s.pending)+",\"usb_lost\":"+number(s.lost);
  body += ",\"rx_bps\":"+String(s.rxRate)+",\"tx_bps\":"+String(s.txRate)+",\"uptime_ms\":"+String(millis());
  body += ",\"uart_errors\":"+String(uartErrors.load())+",\"uart_breaks\":"+String(uartBreaks.load())+",\"usb_dropped\":"+String(usbDroppedBytes.load());
  body += String(",\"psram\":")+(usingPSRAM?"true":"false")+",\"usb_connected\":"+(USBSerial?"true":"false")+",\"web_input\":"+(s.webInput?"true":"false")+",\"owns_input\":"+(s.ownsInput?"true":"false")+"}";
  body.remove(body.length()-1);
  body += ",\"led_mode\":\""+String(ledMode)+"\",\"led_rgb\":["+String((ledColor>>16)&255)+","+String((ledColor>>8)&255)+","+String(ledColor&255)+"]}";
  server.send(200, "application/json", body);
 });
 server.on("/api/stream", HTTP_GET, [] {
  if (!noteWebClient()) return;
  uint64_t cursor;
  if (!unsignedNumber(server.arg("cursor"), cursor)) { server.send(400,"text/plain","Invalid cursor"); return; }
  static uint8_t block[WEB_BLOCK_BYTES]; ByteHistory::Read result; bool ahead;
  { StateLock lock; ahead = cursor > history.head(); result = history.copy(cursor, block, sizeof(block)); }
  if (ahead) { server.send(409,"text/plain","Cursor is ahead; reload after device restart"); return; }
  server.sendHeader("X-Start", number(result.start)); server.sendHeader("X-Next", number(result.next)); server.sendHeader("X-Lost", number(result.lost));
  server.setContentLength(result.size); server.send(200,"application/octet-stream","");
  if (result.size) server.sendContent(reinterpret_cast<const char *>(block),result.size);
 });
 server.on("/api/input", HTTP_POST, [] {
  if (!noteWebClient()) return;
  const String client = server.header("X-Client-Id");
  if (!validClient(client) || (server.arg("enable") != "0" && server.arg("enable") != "1")) { server.send(400,"text/plain","Invalid input request"); return; }
  bool conflict = false;
  { StateLock lock; const bool active = hasWebInputLocked(); conflict = active && client != inputOwner;
   if (!conflict) { if (server.arg("enable") == "1") { memcpy(inputOwner,client.c_str(),33); inputLeaseUntil=millis()+10000; } else { inputOwner[0]=0; xMessageBufferReset(webInput); } }
  }
  server.send(conflict?409:200,"text/plain",conflict?"Another page owns input":"OK");
 });
 server.on("/api/send", HTTP_POST, [] {
  if (!noteWebClient()) return; if (!ownInput()) { server.send(409,"text/plain","Enable web input first"); return; }
  uint8_t bytes[1024]; size_t count;
  if (!decodeHex(server.arg("plain"),bytes,sizeof(bytes),count) || !count) { server.send(400,"text/plain","Invalid packet"); return; }
  size_t sent; { StateLock lock; sent = xMessageBufferSend(webInput,bytes,count,0); }
  server.send(sent==count?200:429,"text/plain",sent==count?"OK":"Input queue full");
 });
 server.on("/api/baud", HTTP_POST, [] {
  if (!noteWebClient()) return; if (!ownInput()) { server.send(409,"text/plain","Enable web input first"); return; }
  uint64_t baud;
  if (!unsignedNumber(server.arg("value"),baud) || baud<1200 || baud>3000000) { server.send(400,"text/plain","Invalid baud"); return; }
  requestedWebBaud.store(baud); // applied by the UART-owning task
  server.send(200,"text/plain","OK");
 });
 server.on("/api/wave/arm", HTTP_POST, [] {
  if (!noteWebClient()) return;
  const String pin=server.arg("pin");
  if (pin!="17" && pin!="18") { server.send(400,"text/plain","Invalid signal pin"); return; }
  const bool okay=wave.arm(pin.toInt(),activeBaud.load()); captureActive.store(wave.busy());
  server.send(okay?200:409,"text/plain",okay?"OK":"Capture busy or unavailable");
 });
 server.on("/api/wave", HTTP_GET, [] { if (noteWebClient()) server.send(200,"application/json",wave.json()); });
 server.onNotFound([] { responseHeaders(); server.send(404,"text/plain","Not found"); });
}
void updateLED() {
 static uint32_t updated=0; static uint32_t previous=UINT32_MAX;
 const uint32_t now=millis(); if(now-updated<20)return; updated=now;
 const Metrics s=metrics(); uint8_t r=0,g=0,b=0;
 const uint32_t rxAt=rxActivity.load(),txAt=txActivity.load();
 const bool receiving=rxAt && now-rxAt<LED_ACTIVITY_MS;
 const bool sending=txAt && now-txAt<LED_ACTIVITY_MS;
 const uint32_t phase=now%2000;
 const uint8_t breath=16+(phase<1000?phase:2000-phase)*48/1000;
 if(uartErrors.load() || usbDroppedBytes.load() || s.lost){r=(now/250)%2?80:8;ledMode="error";}
 else if(sending || receiving){
  // Show both directions during a quick request/reply instead of TX hiding RX.
  if(sending && (!receiving || (now/100)%2)){r=96;g=40;ledMode="tx";}
  else {r=48;b=96;ledMode="rx";}
 }
 else if(captureActive.load()){g=32;b=80;ledMode="capture";}
 else if(USBSerial || (s.lastWeb && now-s.lastWeb<3000)){g=breath;ledMode="online";}
 else if(WiFi.status()==WL_CONNECTED){g=32;b=48;ledMode="network-ready";}
 else {b=breath;ledMode="connecting";}
 const uint32_t color=(static_cast<uint32_t>(r)<<16)|(static_cast<uint32_t>(g)<<8)|b;
 if(color!=previous){rgbLedWrite(RGB_PIN,r,g,b);previous=color;}
 ledColor=color;
}
void webTask(void *) {
 WiFi.mode(WIFI_STA); WiFi.setSleep(false); WiFi.setAutoReconnect(true); networkRequested.store(true);
 configureRoutes(); server.begin(); wave.begin();
 uint32_t rateAt=millis(); uint64_t previousRX=0,previousTX=0; bool previouslyConnected=false;
 for(;;) {
  if(networkRequested.exchange(false)) {
   String ssid,password; { StateLock lock; ssid=networkSSID; password=networkPassword; }
   if(ssid.length()){WiFi.disconnect(false,false);WiFi.begin(ssid.c_str(),password.c_str());}
  }
  const bool connected=WiFi.status()==WL_CONNECTED;
  if(connected && !previouslyConnected)Serial.printf("NET CONNECTED ip=%s\n",WiFi.localIP().toString().c_str());
  previouslyConnected=connected;
  wave.poll(); captureActive.store(wave.busy());
  server.handleClient();
  const uint32_t now=millis();
  if(now-rateAt>=1000){StateLock lock;const uint32_t elapsed=now-rateAt;rxRate=(history.head()-previousRX)*1000/elapsed;txRate=(toTarget-previousTX)*1000/elapsed;previousRX=history.head();previousTX=toTarget;rateAt=now;}
  updateLED();vTaskDelay(1);
 }
}
void setup() {
 rgbLedWrite(RGB_PIN,0,0,48);
 Serial.begin(115200); delay(150); controlLine.reserve(256);
 stateMutex=xSemaphoreCreateMutex();webInput=xMessageBufferCreate(4096);
 uint8_t *storage=static_cast<uint8_t *>(heap_caps_malloc(HISTORY_BYTES,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT));
 usingPSRAM=storage!=nullptr;
 if(!storage)storage=static_cast<uint8_t *>(heap_caps_malloc(UART_RX_BYTES,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT));
 if(!stateMutex || !webInput || !storage){rgbLedWrite(RGB_PIN,24,0,0);Serial.println("BRIDGE ERROR memory allocation");while(true)delay(1000);}
 history.begin(storage,usingPSRAM?HISTORY_BYTES:UART_RX_BYTES);
 Preferences prefs;
 if(prefs.begin("uartbridge",false)){
  networkSSID=prefs.getString("ssid","");networkPassword=prefs.getString("password","");prefs.remove("token");

  prefs.end();
 }
 if(!startTargetUART(DEFAULT_BAUD) || USBSerial.setRxBufferSize(USB_RX_BYTES)!=USB_RX_BYTES){Serial.println("BRIDGE ERROR interface initialization");while(true)delay(1000);}
 USBSerial.setTxTimeoutMs(2);USBSerial.enableReboot(false);USBSerial.onEvent(onCDC);USB.productName("ESP32-S3 UART Bridge");USBSerial.begin();USB.begin();
 Serial.println("BRIDGE READY version=2: USB CDC + LAN web terminal; RX17 TX18 GND; COM diagnostics only");printStatus();
 if(xTaskCreatePinnedToCore(bridgeTask,"uart-bridge",8192,nullptr,3,nullptr,1)!=pdPASS || xTaskCreatePinnedToCore(webTask,"web-monitor",16384,nullptr,1,nullptr,0)!=pdPASS){Serial.println("BRIDGE ERROR task allocation");while(true)delay(1000);}
}
void loop(){delay(1000);}
