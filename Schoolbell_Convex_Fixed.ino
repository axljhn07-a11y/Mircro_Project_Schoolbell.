// ═══════════════════════════════════════════════════════════════════
//  School Bell System v3
//  ESP32-S3 · DFPlayer Mini · SSD1306 OLED · DS3231 RTC · SD Card
//
//  Libraries required:
//    Adafruit SSD1306 · Adafruit GFX · RTClib · DFRobotDFPlayerMini
//
//  SD card: /schedule.csv  format → HH,MM,TRACK,LABEL
//
//  Navigation (consistent across all screens):
//    OK   = enter / confirm / select
//    BACK = go back / cancel
//    UP   = scroll up / increment
//    DOWN = scroll down / decrement
//    TEST = shortcut (play/pause from anywhere)
// ═══════════════════════════════════════════════════════════════════

#include <Wire.h>
#include <SPI.h>
#include <SD.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <RTClib.h>
#include "DFRobotDFPlayerMini.h"

// ── WiFi globals (declared early so drawClock can reference deviceIP) ─
#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
const char* WIFI_SSID    = "vivo Y01";
const char* WIFI_PASS    = "8bece7itdxgwhsz";
const char* AP_SSID      = "SchoolBell-Setup";
const char* AP_PASS      = "bell12345";
const uint32_t WIFI_TIMEOUT_MS = 15000;

// ── Convex IoT config ─────────────────────────────────────────────────
// Get these from: Convex Dashboard → your project → Settings → URL & Deploy Key
const char* CONVEX_SITE_URL = "https://sleek-rabbit-82.convex.site";  // ← replace
// Convex HTTP action endpoints
#define CV_PUSH_STATUS   "/pushStatus"
#define CV_PUSH_SCHEDULE "/pushSchedule"
#define CV_PUSH_DAYMAP   "/pushDayMap"
#define CV_PUSH_FILES    "/pushFiles"
#define CV_LOG_HISTORY   "/logHistory"
#define CV_GET_CMD       "/getPendingCommand"
#define CV_MARK_DONE     "/markCommandExecuted"

uint32_t cvStatusTick = 0;
uint32_t cvCmdTick    = 0;
WebServer server(80);
String    deviceIP   = "Booting...";
bool      apMode     = false;
String    activeFile  = "/schedule.csv";  // currently loaded CSV
// Day-of-week schedule map: index 0=Sun..6=Sat, empty string = no override
String    dayMap[7]    = {"","","","","","",""};
uint8_t   lastAutoDay  = 255;  // track day changes for auto-switch


// ── Pins ─────────────────────────────────────────────────────────────
static const int PIN_I2C_SDA = 8,  PIN_I2C_SCL = 9;
static const int PIN_DF_TX   = 17, PIN_DF_RX   = 18;
static const int PIN_BTN_UP  = 4,  PIN_BTN_DOWN = 21;
static const int PIN_BTN_OK  = 6,  PIN_BTN_BACK = 1, PIN_BTN_TEST = 2;
static const int PIN_SD_SCK  = 12, PIN_SD_MISO  = 13;
static const int PIN_SD_MOSI = 11, PIN_SD_CS    = 10;

// ── Button map ───────────────────────────────────────────────────────
#define B_BACK 0
#define B_TEST 1
#define B_UP   2
#define B_OK   3
#define B_DOWN 4
#define N_BTNS 5
const uint8_t BPIN[N_BTNS] = { PIN_BTN_BACK, PIN_BTN_TEST,
                                PIN_BTN_UP,   PIN_BTN_OK, PIN_BTN_DOWN };
bool bRaw[N_BTNS]={}, bStable[N_BTNS]={}, bPrev[N_BTNS]={}, bJP[N_BTNS]={};
uint32_t bTimer[N_BTNS]={};
#define DEBOUNCE_MS 45

void readButtons() {
  uint32_t t = millis();
  for (int i = 0; i < N_BTNS; i++) {
    bool r = digitalRead(BPIN[i]) == LOW;
    if (r != bRaw[i]) { bRaw[i] = r; bTimer[i] = t; }
    bPrev[i] = bStable[i];
    if (t - bTimer[i] >= DEBOUNCE_MS) bStable[i] = r;
    bJP[i] = (!bPrev[i] && bStable[i]);
  }
}

// ── OLED ─────────────────────────────────────────────────────────────
#define SW 128
#define SH  64
Adafruit_SSD1306 oled(SW, SH, &Wire, -1);

// ── RTC ──────────────────────────────────────────────────────────────
RTC_DS3231 rtc;
bool rtcOk = false;

// ── DFPlayer ─────────────────────────────────────────────────────────
HardwareSerial      dfs(1);
DFRobotDFPlayerMini dfp;
bool dfOk    = false;
int  nTracks = 0;
int  curVol  = 25;

// ── Schedule ─────────────────────────────────────────────────────────
#define MAX_SCH 40
#define LBL_LEN 14
struct Bell { uint8_t hh, mm, track; bool on; char lbl[LBL_LEN]; };
Bell sch[MAX_SCH];
int  nSch = 0;
uint8_t lastBH = 255, lastBM = 255;

// ── Player ───────────────────────────────────────────────────────────
enum PlayState { PS_IDLE, PS_PLAY, PS_PAUSE };
PlayState pState   = PS_IDLE;
int    pTrack   = 0;
int    browSel  = 1;

// ── Screens ──────────────────────────────────────────────────────────
enum AppScr {
  SCR_CLOCK,        // home — time + next bell
  SCR_MENU,         // main menu
  SCR_DATETIME,     // date & time setter
  SCR_SCHEDULE,     // schedule list
  SCR_SCHED_EDIT,   // edit one bell entry
  SCR_MUSIC,        // music browser + play
  SCR_VOLUME,       // volume control
  SCR_SETTINGS      // settings (future)
};
AppScr scr = SCR_CLOCK;
AppScr prevScr = SCR_CLOCK;   // for BACK navigation

// ── Menu ─────────────────────────────────────────────────────────────
// Each item: label, icon char, target screen
struct MenuItem { const char* label; char icon; AppScr target; };
const MenuItem MENU[] = {
  { "Date & Time",  'T', SCR_DATETIME },
  { "Schedule",     'S', SCR_SCHEDULE },
  { "Music",        'M', SCR_MUSIC    },
  { "Volume",       'V', SCR_VOLUME   },
  { "Settings",     '#', SCR_SETTINGS },
  { "Exit",         '<', SCR_CLOCK    },
};
const int N_MENU = sizeof(MENU) / sizeof(MENU[0]);
int  menuSel = 0;

// ── Schedule list state ───────────────────────────────────────────────
int  schSel   = 0;   // selected row (0..nSch = entries, nSch = add new)
int  editIdx  = -1;
int  editFld  = 0;
Bell editBell;

// ── DateTime edit ────────────────────────────────────────────────────
struct DTE { int16_t yr; uint8_t mo,dy,hh,mm; };
DTE  dte;
int  dteFld = 0;  // 0=yr 1=mo 2=dy 3=hh 4=mm

// ── Volume edit ──────────────────────────────────────────────────────
bool volEdit = false;
bool volHU = false, volHD = false;
uint32_t volRep = 0;
#define VOL_DELAY 450
#define VOL_RATE  130

// ── Scroll-scroll state for clock screen ─────────────────────────────
int clkScroll = 0;

// ── 12-hour helpers ───────────────────────────────────────────────────
int         h12(int h) { return h == 0 ? 12 : h > 12 ? h - 12 : h; }
const char* ap(int h)  { return h < 12 ? "AM" : "PM"; }
void        fmt12(char* b, int h, int m) { snprintf(b,9,"%2d:%02d%s",h12(h),m,ap(h)); }

// ── DFPlayer helpers ─────────────────────────────────────────────────
void dfDrain() { while (dfs.available()) dfs.read(); }
void dfPlay(int t) { if (!dfOk) return; dfDrain(); dfp.play(t); delay(30); }
void dfStop()      { if (!dfOk) return; dfDrain(); dfp.stop();  delay(30); }
void dfPause()     { if (!dfOk) return; dfDrain(); dfp.pause(); delay(30); }
void dfResume()    { if (!dfOk) return; dfDrain(); dfp.start(); delay(30); }
void dfVol(int v)  { if (!dfOk) return; dfp.volume(v); delay(80); }

// ── Schedule IO ──────────────────────────────────────────────────────
void schSort() {
  for (int i=0;i<nSch-1;i++)
    for (int j=i+1;j<nSch;j++) {
      uint16_t a=sch[i].hh*60+sch[i].mm, b=sch[j].hh*60+sch[j].mm;
      if (b<a) { Bell t=sch[i]; sch[i]=sch[j]; sch[j]=t; }
    }
}


// ── Day-map IO (/daymap.csv: DAY,FILE per line) ───────────────────────
// e.g.:  Mon,/regular_day.csv
const char* DAY_ABBR[] = {"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};

void dayMapLoad() {
  for (int i=0;i<7;i++) dayMap[i]="";
  if (!SD.exists("/daymap.csv")) return;
  File f = SD.open("/daymap.csv");
  if (!f) return;
  while (f.available()) {
    String ln = f.readStringUntil('\n'); ln.trim();
    if (!ln.length() || ln[0]=='#') continue;
    int c = ln.indexOf(',');
    if (c<0) continue;
    String day  = ln.substring(0,c); day.trim();
    String path = ln.substring(c+1);  path.trim();
    for (int i=0;i<7;i++) {
      if (day.equalsIgnoreCase(DAY_ABBR[i])) { dayMap[i]=path; break; }
    }
  }
  f.close();
  Serial.println(F("dayMapLoad: done"));
}

void dayMapSave() {
  if (SD.exists("/daymap.csv")) SD.remove("/daymap.csv");
  File f = SD.open("/daymap.csv", FILE_WRITE);
  if (!f) return;
  f.println(F("# Day schedule map — DAY,/file.csv"));
  f.println(F("# Days: Sun Mon Tue Wed Thu Fri Sat"));
  f.println(F("# Leave a day empty to keep last loaded schedule"));
  for (int i=0;i<7;i++) {
    if (dayMap[i].length()) {
      f.print(DAY_ABBR[i]); f.print(','); f.println(dayMap[i]);
    }
  }
  f.close();
  Serial.println(F("dayMapSave: done"));
}

// Call each loop iteration — auto-switches schedule at midnight or on boot
// Forward declarations — schLoad defined after checkDaySwitch
void schLoad(const char* path);
void schLoad() { schLoad(nullptr); }  // no-arg overload for boot call

void checkDaySwitch() {
  if (!rtcOk) return;
  DateTime n = rtc.now();
  uint8_t d = n.dayOfTheWeek();  // 0=Sun..6=Sat
  if (d == lastAutoDay) return;   // same day — nothing to do
  lastAutoDay = d;
  if (dayMap[d].length() && SD.exists(dayMap[d].c_str())) {
    Serial.print(F("Auto-switching schedule for day "));
    Serial.print(DAY_ABBR[d]);
    Serial.print(F(": ")); Serial.println(dayMap[d]);
    schLoad(dayMap[d].c_str());
  }
}

// ── Normalize path: always ensure leading slash ──────────────────────
String normPath(const char* p) {
  String s = String(p); s.trim();
  if (!s.startsWith("/")) s = "/" + s;
  return s;
}

void schLoad(const char* path) {
  if (path && strlen(path)) activeFile = normPath(path);
  nSch = 0;

  // Retry up to 3 times — SD can be slow after WiFi activity
  File f;
  for (int attempt = 0; attempt < 3; attempt++) {
    if (SD.exists(activeFile.c_str())) {
      f = SD.open(activeFile.c_str());
      if (f) break;
    }
    delay(120);
  }
  if (!f) {
    Serial.print(F("schLoad: failed to open: ")); Serial.println(activeFile);
    return;
  }

  while (f.available() && nSch < MAX_SCH) {
    String ln = f.readStringUntil('\n'); ln.trim();
    if (!ln.length() || ln[0]=='#') continue;
    if (ln.endsWith("\r")) ln.remove(ln.length()-1);
    // Skip header line
    if (ln.startsWith("hh") || ln.startsWith("HH")) continue;
    int a=ln.indexOf(','), b=ln.indexOf(',',a+1); if (a<0||b<0) continue;
    int c=ln.indexOf(',',b+1);
    Bell& e=sch[nSch];
    e.hh=(uint8_t)ln.substring(0,a).toInt();
    e.mm=(uint8_t)ln.substring(a+1,b).toInt();
    if (c<0) { e.track=(uint8_t)ln.substring(b+1).toInt(); strcpy(e.lbl,"Bell"); }
    else {
      e.track=(uint8_t)ln.substring(b+1,c).toInt();
      String lb=ln.substring(c+1); lb.trim();
      strncpy(e.lbl,lb.c_str(),LBL_LEN-1); e.lbl[LBL_LEN-1]=0;
    }
    e.on=true;
    if (e.hh>23||e.mm>59||e.track<1||e.track>99) continue;
    nSch++;
  }
  f.close();
  schSort();
  Serial.print(F("schLoad OK: ")); Serial.print(activeFile);
  Serial.print(F(" bells=")); Serial.println(nSch);
}

void schSave() {
  schSort();
  if (SD.exists(activeFile.c_str())) SD.remove(activeFile.c_str());
  File f=SD.open(activeFile.c_str(),FILE_WRITE); if(!f) return;
  f.println(F("# School Bell Schedule — HH,MM,TRACK,LABEL"));
  for (int i=0;i<nSch;i++) {
    char buf[48];
    snprintf(buf,sizeof(buf),"%02d,%02d,%d,%s",
      sch[i].hh,sch[i].mm,sch[i].track,sch[i].lbl);
    f.println(buf);
  }
  f.close();
}

int nextBell(uint8_t hh, uint8_t mm) {
  if (!nSch) return -1;
  uint16_t now=hh*60+mm;
  for (int i=0;i<nSch;i++)
    if ((uint16_t)(sch[i].hh*60+sch[i].mm)>now) return i;
  return 0;
}

void checkBells() {
  if (!rtcOk||!nSch) return;
  DateTime n=rtc.now();
  uint8_t h=n.hour(),m=n.minute();
  if (h==lastBH&&m==lastBM) return;
  lastBH=h; lastBM=m;
  for (int i=0;i<nSch;i++) {
    if (sch[i].on&&sch[i].hh==h&&sch[i].mm==m) {
      if (pState!=PS_IDLE) dfStop();
      delay(60); dfPlay(sch[i].track);
      pState=PS_PLAY; pTrack=sch[i].track; return;
    }
  }
}

// ════════════════════════════════════════════════════════════════════
//  OLED HELPERS
// ════════════════════════════════════════════════════════════════════
void ctrPrint(const char* s, int y, int sz=1) {
  oled.setTextSize(sz);
  int16_t x1,y1; uint16_t w,h;
  oled.getTextBounds(s,0,y,&x1,&y1,&w,&h);
  oled.setCursor((SW-(int16_t)w)/2,y); oled.print(s);
}

// Draw a title bar with back arrow
void titleBar(const char* t) {
  oled.fillRect(0,0,SW,11,SSD1306_WHITE);
  oled.setTextColor(SSD1306_BLACK);
  oled.setTextSize(1);
  oled.setCursor(2,2); oled.print(F("<"));
  int16_t x1,y1; uint16_t w,h;
  oled.getTextBounds(t,0,2,&x1,&y1,&w,&h);
  oled.setCursor((SW-(int16_t)w)/2,2); oled.print(t);
  oled.setTextColor(SSD1306_WHITE);
}

// Draw a highlighted menu row
void menuRow(int y, bool sel, const char* txt) {
  if (sel) {
    oled.fillRect(0,y,SW,11,SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
  } else {
    oled.setTextColor(SSD1306_WHITE);
  }
  oled.setTextSize(1);
  oled.setCursor(4,y+2); oled.print(txt);
  oled.setTextColor(SSD1306_WHITE);
}

// Editable field box
void fieldBox(int x,int y,int bw,int bh,bool act,const char* v) {
  if (act) { oled.fillRect(x-1,y-1,bw,bh,SSD1306_WHITE); oled.setTextColor(SSD1306_BLACK); }
  else     { oled.drawRect(x-1,y-1,bw,bh,SSD1306_WHITE); oled.setTextColor(SSD1306_WHITE); }
  oled.setTextSize(1); oled.setCursor(x,y); oled.print(v);
  oled.setTextColor(SSD1306_WHITE);
}

// Status bar at bottom
void statusBar(const char* txt) {
  oled.fillRect(0,55,SW,9,SSD1306_WHITE);
  oled.setTextColor(SSD1306_BLACK);
  oled.setTextSize(1); oled.setCursor(2,56); oled.print(txt);
  oled.setTextColor(SSD1306_WHITE);
}

// ════════════════════════════════════════════════════════════════════
//  SCR_CLOCK — home
// ════════════════════════════════════════════════════════════════════
static const char* DNM[]={"Sun","Mon","Tue","Wed","Thu","Fri","Sat"};
static const char* MNM[]={ "","Jan","Feb","Mar","Apr","May","Jun",
                             "Jul","Aug","Sep","Oct","Nov","Dec"};
void drawClock() {
  oled.clearDisplay();
  DateTime n = rtcOk ? rtc.now() : DateTime(2026,1,1,0,0,0);

  // Date line
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  char db[22];
  snprintf(db,sizeof(db),"%s, %s %d %d",
    DNM[n.dayOfTheWeek()],MNM[n.month()],n.day(),n.year());
  ctrPrint(db,0);

  // Big time — size 2 (12px chars) leaves room for AM/PM + seconds
  char tb[8]; snprintf(tb,sizeof(tb),"%2d:%02d",h12(n.hour()),n.minute());
  oled.setTextSize(2);
  // "12:59" at size 2 = 60px wide, centred in left 90px
  oled.setCursor(14,14); oled.print(tb);

  // AM/PM (top right) and seconds (below AM/PM)
  oled.setTextSize(1);
  oled.setCursor(100,14); oled.print(ap(n.hour()));
  char sb[4]; snprintf(sb,sizeof(sb),":%02d",n.second());
  oled.setCursor(100,24); oled.print(sb);

  // Divider
  oled.drawFastHLine(0,32,SW,SSD1306_WHITE);

  // Next bell
  oled.setTextSize(1);
  if (!nSch) {
    oled.setCursor(4,36); oled.print(F("No schedule — press OK"));
  } else {
    int base = nextBell(n.hour(),n.minute());
    int show = (base + clkScroll) % nSch; if (show<0) show=0;
    char bt[9]; fmt12(bt,sch[show].hh,sch[show].mm);
    char bb[22]; snprintf(bb,sizeof(bb),"Next: %s  T%d",bt,sch[show].track);
    oled.setCursor(0,35); oled.print(bb);
    oled.setCursor(0,45); oled.print(sch[show].lbl);
  }

  // Footer
  if (pState==PS_PLAY) {
    char ps[22]; snprintf(ps,sizeof(ps),">> T%d  BACK=stop",pTrack);
    statusBar(ps);
  } else if (pState==PS_PAUSE) {
    char ps[22]; snprintf(ps,sizeof(ps),"|| T%d  TEST=resume",pTrack);
    statusBar(ps);
  } else {
    // Show IP address on clock footer instead of static hint
    char ipline[24];
    snprintf(ipline, sizeof(ipline), "%s", deviceIP.c_str());
    statusBar(ipline);
  }
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_MENU — main menu (icon + label, scrollable)
// ════════════════════════════════════════════════════════════════════
void drawMenu() {
  oled.clearDisplay();
  titleBar("MENU");

  // Show 4 rows; centre selection in window
  int win = menuSel - 1; if (win<0) win=0;
  if (win+4>N_MENU) win=max(0,N_MENU-4);

  for (int r=0; r<4; r++) {
    int idx=win+r; if (idx>=N_MENU) break;
    int y=12+r*11;
    char row[24];
    snprintf(row,sizeof(row),"[%c] %s",MENU[idx].icon,MENU[idx].label);
    menuRow(y,(idx==menuSel),row);
  }

  // Scroll indicator
  if (N_MENU>4) {
    oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
    if (win>0)          { oled.setCursor(122,12); oled.print(F("^")); }
    if (win+4<N_MENU)   { oled.setCursor(122,44); oled.print(F("v")); }
  }

  statusBar("OK=Open  BACK=Home  ^v=nav");
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_DATETIME — set date and time
// ════════════════════════════════════════════════════════════════════
void drawDateTime() {
  oled.clearDisplay();
  titleBar("Date & Time");

  // Current stored values preview in 12h
  char prev[9]; fmt12(prev,dte.hh,dte.mm);

  // Date row: DD / MM / YYYY
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(2,14); oled.print(F("Date:"));
  char db[3],mb[3],yb[5];
  snprintf(db,sizeof(db),"%02d",dte.dy);
  snprintf(mb,sizeof(mb),"%02d",dte.mo);
  snprintf(yb,sizeof(yb),"%04d",dte.yr);
  fieldBox(36,14,16,10,(dteFld==2),db);
  oled.setCursor(53,14); oled.print(F("/"));
  fieldBox(58,14,16,10,(dteFld==1),mb);
  oled.setCursor(75,14); oled.print(F("/"));
  fieldBox(80,14,28,10,(dteFld==0),yb);

  // Time row: HH : MM  →  12h preview
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(2,28); oled.print(F("Time:"));
  char hb[3],minb[3];
  snprintf(hb,sizeof(hb),"%02d",dte.hh);
  snprintf(minb,sizeof(minb),"%02d",dte.mm);
  fieldBox(36,28,16,10,(dteFld==3),hb);
  oled.setCursor(53,28); oled.print(F(":"));
  fieldBox(58,28,16,10,(dteFld==4),minb);
  oled.setCursor(78,28); oled.setTextColor(SSD1306_WHITE);
  oled.print(prev);  // 12h preview

  // Field hint
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(2,42);
  const char* fnames[]={"Year","Month","Day","Hour(24h)","Minute"};
  char hint[22]; snprintf(hint,sizeof(hint),"Editing: %s",fnames[dteFld]);
  oled.print(hint);

  statusBar(dteFld<4 ? "OK=next  BACK=prev  ^v=chg"
                     : "OK=SAVE  BACK=cancel");
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_SCHEDULE — schedule list + add
// ════════════════════════════════════════════════════════════════════
void drawSchedule() {
  oled.clearDisplay();
  titleBar("Schedule");

  int total = nSch + 1;  // entries + "Add New"
  int win = schSel - 1; if (win<0) win=0;
  if (win+4>total) win=max(0,total-4);

  for (int r=0; r<4; r++) {
    int idx=win+r; if (idx>=total) break;
    int y=12+r*11;
    char row[24];
    if (idx==nSch) {
      snprintf(row,sizeof(row),"[+] Add New Bell");
    } else {
      char t12[9]; fmt12(t12,sch[idx].hh,sch[idx].mm);
      snprintf(row,sizeof(row),"%s T%d %s",t12,sch[idx].track,sch[idx].lbl);
    }
    menuRow(y,(idx==schSel),row);
  }

  if (total>4) {
    oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
    if (win>0)        { oled.setCursor(122,12); oled.print(F("^")); }
    if (win+4<total)  { oled.setCursor(122,44); oled.print(F("v")); }
  }

  statusBar("OK=Edit  BACK=Menu  ^v=scroll");
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_SCHED_EDIT — edit one bell entry
// ════════════════════════════════════════════════════════════════════
void drawSchedEdit() {
  oled.clearDisplay();
  titleBar(editIdx==-1 ? "Add Bell" : "Edit Bell");

  // HH : MM  →  12h preview
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(2,14); oled.print(F("Time:"));
  char hb[3],mb[3];
  snprintf(hb,sizeof(hb),"%02d",editBell.hh);
  snprintf(mb,sizeof(mb),"%02d",editBell.mm);
  fieldBox(36,14,16,10,(editFld==0),hb);
  oled.setCursor(53,14); oled.print(F(":"));
  fieldBox(58,14,16,10,(editFld==1),mb);
  char prev[9]; fmt12(prev,editBell.hh,editBell.mm);
  oled.setCursor(78,14); oled.print(prev);

  // Track
  oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(2,28); oled.print(F("Track:"));
  char tb[4]; snprintf(tb,sizeof(tb),"%3d",editBell.track);
  fieldBox(46,28,22,10,(editFld==2),tb);

  // Label (display only — edit via csv)
  oled.setCursor(2,42); oled.setTextColor(SSD1306_WHITE);
  oled.print(F("Label: ")); oled.print(editBell.lbl);

  // Confirm / Delete
  if (editFld==3) {
    oled.fillRect(0,54,60,10,SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
    oled.setCursor(2,56); oled.print(F("OK=SAVE"));
    oled.setTextColor(SSD1306_WHITE);
    if (editIdx>=0) { oled.setCursor(64,56); oled.print(F("TEST=DELETE")); }
    else            { oled.setCursor(64,56); oled.print(F("BACK=cancel")); }
  } else {
    statusBar("OK=next  BACK=prev/exit  ^v");
  }
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_MUSIC — track browser + transport
// ════════════════════════════════════════════════════════════════════
void drawMusic() {
  oled.clearDisplay();
  titleBar("Music Player");

  if (!dfOk) {
    oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(4,20); oled.print(F("DFPlayer not found"));
    oled.setCursor(4,32); oled.print(F("Check GPIO17/18"));
    statusBar("BACK=Menu");
    oled.display(); return;
  }
  if (nTracks==0) {
    oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(4,20); oled.print(F("No tracks on SD card"));
    oled.setCursor(4,32); oled.print(F("Add MP3/ folder"));
    statusBar("BACK=Menu");
    oled.display(); return;
  }

  // Status header
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0,12);
  if      (pState==PS_PLAY)  { oled.print(F(">> Playing T")); oled.print(pTrack); }
  else if (pState==PS_PAUSE) { oled.print(F("|| Paused  T")); oled.print(pTrack); }
  else                        { oled.print(F("-- Stopped")); }

  // Track list (window of 3)
  int win = browSel-2; if (win<1) win=1;
  if (win+2>nTracks) win=max(1,nTracks-2);
  for (int r=0; r<3; r++) {
    int t=win+r; if (t>nTracks) break;
    int y=23+r*11;
    char row[20]; snprintf(row,sizeof(row)," Track %02d",t);
    if (t==pTrack)
      snprintf(row,sizeof(row),"%s Track %02d",
        pState==PS_PAUSE?"||":">>" ,t);
    menuRow(y,(t==browSel),row);
  }

  statusBar("OK=Play  TEST=Pause  ^v=sel");
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_VOLUME — volume control
// ════════════════════════════════════════════════════════════════════
void drawVolume() {
  oled.clearDisplay();
  titleBar("Volume");

  // Big number with edit highlight
  if (volEdit) {
    oled.fillRect(30,12,50,26,SSD1306_WHITE);
    oled.setTextColor(SSD1306_BLACK);
  } else {
    oled.drawRect(30,12,50,26,SSD1306_WHITE);
    oled.setTextColor(SSD1306_WHITE);
  }
  oled.setTextSize(3);
  char vb[4]; snprintf(vb,sizeof(vb),"%2d",curVol);
  oled.setCursor(36,14); oled.print(vb);

  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(84,18); oled.print(F("/ 30"));
  if (volEdit) {
    oled.setCursor(84,12); oled.print(F("^ UP"));
    oled.setCursor(84,28); oled.print(F("v DN"));
  }

  // Bar
  int bw = map(curVol,0,30,0,110);
  oled.drawRect(8,42,112,8,SSD1306_WHITE);
  if (bw>0) oled.fillRect(8,42,bw,8,SSD1306_WHITE);
  oled.setCursor(8,52);  oled.print(F("Min"));
  oled.setCursor(98,52); oled.print(F("Max"));

  statusBar(volEdit ? "^v=adjust  OK/BCK=save"
                    : "OK=adjust  BACK=Menu");
  oled.display();
}

// ════════════════════════════════════════════════════════════════════
//  SCR_SETTINGS — placeholder for future options
// ════════════════════════════════════════════════════════════════════
void drawSettings() {
  oled.clearDisplay();
  titleBar("Settings");
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(4,20); oled.print(F("Coming soon..."));
  oled.setCursor(4,32); oled.print(F("Future: brightness,"));
  oled.setCursor(4,42); oled.print(F("auto-off, contrast"));
  statusBar("BACK=Menu");
  oled.display();
}

// ── Draw router ───────────────────────────────────────────────────────
void draw() {
  switch (scr) {
    case SCR_CLOCK:      drawClock();     break;
    case SCR_MENU:       drawMenu();      break;
    case SCR_DATETIME:   drawDateTime();  break;
    case SCR_SCHEDULE:   drawSchedule();  break;
    case SCR_SCHED_EDIT: drawSchedEdit(); break;
    case SCR_MUSIC:      drawMusic();     break;
    case SCR_VOLUME:     drawVolume();    break;
    case SCR_SETTINGS:   drawSettings();  break;
  }
}

#define goTo(s) do { prevScr = scr; scr = (s); } while (0)

// ════════════════════════════════════════════════════════════════════
//  SETUP
// ════════════════════════════════════════════════════════════════════
// ═══════════════════════════════════════════════════════════════════
//  WEB SERVER MODULE — append to school_bell_v3.ino
//  Adds WiFi STA + AP fallback and HTTP REST API
// ═══════════════════════════════════════════════════════════════════
//
//  REQUIRED LIBRARIES (Arduino IDE → Library Manager):
//    - ArduinoJson by Benoit Blanchon  (v6.x or v7.x)
//
//  WIFI SETUP:
//    Edit WIFI_SSID and WIFI_PASS below to match your school WiFi
//    If connection fails after 15 sec, ESP32 starts an AP hotspot:
//      SSID:     SchoolBell-Setup
//      Password: bell12345
//      URL:      http://192.168.4.1
//
//  API endpoints:
//    Bookmark:  http://schoolbell.local  (mDNS — same network only)
//    GET  /              → main HTML page
//    GET  /api/status    → JSON system status (time, next bell, vol, flags)
//    GET  /api/schedule  → JSON array of all bells
//    POST /api/schedule  → replace entire schedule (JSON body)
//    POST /api/play      → play track (body: {"track":N})
//    POST /api/stop      → stop playback
//    POST /api/volume    → set volume (body: {"vol":N})
//    POST /api/time      → sync RTC
//    GET  /api/files     → list all .csv files on SD
//    POST /api/loadfile  → load a .csv as active schedule (body: {"file":"/name.csv"}) (body: {"y":Y,"mo":M,"d":D,"h":H,"mi":M})
// ═══════════════════════════════════════════════════════════════════


// ── WiFi config — EDIT THE WIFI_SSID AND WIFI_PASS NEAR THE TOP OF FILE

// ── HTML page (stored in flash) ──────────────────────────────────────
const char INDEX_HTML[] PROGMEM =
"<!DOCTYPE html>\n"
"<html lang=\"en\">\n"
"<head>\n"
"<meta charset=\"UTF-8\">\n"
"<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n"
"<title>School Bell Control</title>\n"
"<style>\n"
"*{box-sizing:border-box;margin:0;padding:0}\n"
"body{font-family:-apple-system,BlinkMacSystemFont,Segoe UI,sans-serif;background:#0F172A;color:#E2E8F0;padding:12px;max-width:600px;margin:0 auto;line-height:1.5}\n"
"h1{font-size:22px;margin-bottom:6px;color:#60A5FA}\n"
"h2{font-size:15px;color:#94A3B8;margin:18px 0 8px;text-transform:uppercase;letter-spacing:.05em}\n"
".card{background:#1E293B;border:1px solid #334155;border-radius:10px;padding:14px;margin-bottom:10px}\n"
".row{display:flex;justify-content:space-between;align-items:center;padding:6px 0;border-bottom:1px solid #334155}\n"
".row:last-child{border:0}\n"
".label{color:#94A3B8;font-size:13px}\n"
".value{font-weight:500;color:#F1F5F9}\n"
".big{font-size:32px;font-weight:300;text-align:center;margin:8px 0;color:#60A5FA;font-variant-numeric:tabular-nums}\n"
".next{text-align:center;color:#94A3B8;font-size:13px}\n"
"button{background:#3B82F6;color:white;border:0;padding:10px 14px;border-radius:6px;font-size:14px;cursor:pointer;margin:3px}\n"
"button:hover{background:#2563EB}\n"
"button.warn{background:#DC2626}\n"
"button.warn:hover{background:#B91C1C}\n"
"button.ok{background:#10B981}\n"
"button.ok:hover{background:#059669}\n"
"input,select{background:#0F172A;color:#E2E8F0;border:1px solid #475569;padding:7px;border-radius:5px;font-size:14px}\n"
"input[type=number]{width:62px}\n"
"input[type=text]{width:100%}\n"
"input[type=range]{width:100%;accent-color:#3B82F6}\n"
"table{width:100%;border-collapse:collapse;font-size:13px}\n"
"th,td{padding:7px 5px;text-align:left;border-bottom:1px solid #334155}\n"
"th{color:#94A3B8;font-weight:500;font-size:11px;text-transform:uppercase}\n"
".flex{display:flex;gap:8px;align-items:center;flex-wrap:wrap}\n"
".status-pill{display:inline-block;padding:2px 8px;border-radius:99px;font-size:11px;font-weight:500}\n"
".ok-pill{background:#064E3B;color:#6EE7B7}\n"
".fail-pill{background:#7F1D1D;color:#FCA5A5}\n"
".toast{position:fixed;bottom:20px;left:50%;transform:translateX(-50%);background:#10B981;color:white;padding:10px 18px;border-radius:8px;font-size:13px;display:none;z-index:99}\n"
".toast.err{background:#DC2626}\n"
".actions{display:flex;gap:6px}\n"
".actions button{padding:5px 9px;font-size:12px;margin:0}\n"
".center{text-align:center}\n"
"</style>\n"
"</head>\n"
"<body>\n"
"\n"
"<h1>🔔 School Bell Control</h1>\n"
"<div id=\"connStatus\" style=\"font-size:12px;color:#94A3B8;margin-bottom:14px\">Loading...</div>\n"
"\n"
"<!-- DASHBOARD -->\n"
"<div class=\"card\">\n"
"  <div class=\"big\" id=\"bigClock\">--:--</div>\n"
"  <div class=\"next\" id=\"nextBell\">Loading...</div>\n"
"</div>\n"
"\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">System</h2>\n"
"  <div class=\"row\"><span class=\"label\">RTC</span><span id=\"rtcStat\"></span></div>\n"
"  <div class=\"row\"><span class=\"label\">SD card</span><span id=\"sdStat\"></span></div>\n"
"  <div class=\"row\"><span class=\"label\">DFPlayer</span><span id=\"dfStat\"></span></div>\n"
"  <div class=\"row\"><span class=\"label\">Tracks loaded</span><span class=\"value\" id=\"nTracks\">-</span></div>\n"
"  <div class=\"row\"><span class=\"label\">Schedule entries</span><span class=\"value\" id=\"nSch\">-</span></div>\n"
"</div>\n"
"\n"
"<!-- MANUAL CONTROLS -->\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">Manual Control</h2>\n"
"  <div class=\"flex\">\n"
"    <input type=\"number\" id=\"trackNum\" min=\"1\" max=\"999\" value=\"1\">\n"
"    <button class=\"ok\" onclick=\"play()\">▶ Play</button>\n"
"    <button id=\"pauseBtn\" onclick=\"pauseToggle()\">⏸ Pause</button>\n"
"    <button class=\"warn\" onclick=\"stopBell()\">■ Stop</button>\n"
"  </div>\n"
"  <div id=\"playStatus\" style=\"margin-top:10px;font-size:12px;color:#94A3B8\">Status: idle</div>\n"
"</div>\n"
"\n"
"<!-- VOLUME -->\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">Volume <span id=\"volVal\" style=\"color:#60A5FA;float:right\">-</span></h2>\n"
"  <input type=\"range\" id=\"volSlider\" min=\"0\" max=\"30\" value=\"20\" oninput=\"setVol(this.value)\">\n"
"  <div style=\"display:flex;justify-content:space-between;font-size:11px;color:#64748B\"><span>0</span><span>15</span><span>30</span></div>\n"
"</div>\n"
"\n"
"<!-- TIME SYNC -->\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">Date & Time</h2>\n"
"  <div class=\"row\"><span class=\"label\">Device time</span><span class=\"value\" id=\"devTime\">-</span></div>\n"
"  <div class=\"row\"><span class=\"label\">Your computer</span><span class=\"value\" id=\"myTime\">-</span></div>\n"
"  <div style=\"margin-top:10px\"><button class=\"ok\" onclick=\"syncTime()\">⟳ Sync to my computer</button></div>\n"
"</div>\n"
"\n"
"<!-- DAY SCHEDULE MAP -->\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">&#128197; Schedule by Day</h2>\n"
"  <p style=\"font-size:12px;color:#94A3B8;margin-bottom:10px\">\n"
"    Assign a CSV file to each day of the week.<br>\n"
"    Auto-loads at midnight and on device boot. Leave blank to keep current schedule.\n"
"  </p>\n"
"  <table>\n"
"    <thead><tr><th style=\"width:46px\">Day</th><th>CSV File</th></tr></thead>\n"
"    <tbody id=\"dayTable\"><tr><td colspan=\"2\" style=\"color:#64748B;text-align:center;padding:12px\">Loading...</td></tr></tbody>\n"
"  </table>\n"
"  <div style=\"margin-top:10px;display:flex;gap:8px\">\n"
"    <button class=\"ok\" onclick=\"saveDayMap()\">&#128190; Save Day Map</button>\n"
"    <button onclick=\"loadDayMap()\">&#8635; Refresh</button>\n"
"  </div>\n"
"</div>\n"
"\n"
"<!-- FILE MANAGER -->\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">&#128196; Schedule Files on SD</h2>\n"
"  <div id=\"fileList\"><em style=\"color:#64748B\">Loading files...</em></div>\n"
"  <div style=\"margin-top:8px;font-size:11px;color:#64748B\">All .csv files at SD root — tap Load to switch schedule</div>\n"
"</div>\n"
"\n"
"<!-- SCHEDULE EDITOR -->\n"
"<div class=\"card\">\n"
"  <h2 style=\"margin-top:0\">Bell Schedule</h2>\n"
"  <table>\n"
"    <thead><tr><th>Time</th><th>Track</th><th>Label</th><th></th></tr></thead>\n"
"    <tbody id=\"schTable\"></tbody>\n"
"  </table>\n"
"  <div style=\"margin-top:10px\"><button class=\"ok\" onclick=\"addRow()\">+ Add Bell</button>\n"
"  <button onclick=\"saveSch()\">💾 Save Schedule</button></div>\n"
"</div>\n"
"\n"
"<div class=\"toast\" id=\"toast\"></div>\n"
"\n"
"<script>\n"
"let schedule = [];\n"
"\n"
"function toast(m,err){\n"
"  const t=document.getElementById('toast');\n"
"  t.textContent=m; t.className='toast'+(err?' err':'');\n"
"  t.style.display='block'; setTimeout(()=>t.style.display='none',2200);\n"
"}\n"
"\n"
"function pill(ok){\n"
"  return `<span class=\"status-pill ${ok?'ok-pill':'fail-pill'}\">${ok?'OK':'FAIL'}</span>`;\n"
"}\n"
"\n"
"async function loadStatus(){\n"
"  try{\n"
"    const r=await fetch('/api/status'); const s=await r.json();\n"
"    document.getElementById('bigClock').textContent=s.time12;\n"
"    document.getElementById('nextBell').textContent=\n"
"      s.nextBell ? `Next bell: ${s.nextBell.time} — ${s.nextBell.label} (Track ${s.nextBell.track})` : 'No upcoming bells';\n"
"    document.getElementById('rtcStat').innerHTML=pill(s.rtc);\n"
"    document.getElementById('sdStat').innerHTML=pill(s.sd);\n"
"    document.getElementById('dfStat').innerHTML=pill(s.df);\n"
"    document.getElementById('nTracks').textContent=s.tracks;\n"
"    document.getElementById('nSch').textContent=s.schedCount;\n"
"    document.getElementById('volVal').textContent=s.volume;\n"
"    document.getElementById('volSlider').value=s.volume;\n"
"    document.getElementById('devTime').textContent=s.dateFull+' '+s.time12;\n"
"    document.getElementById('connStatus').textContent='✓ Connected to '+s.network;\n"
"    // Update playback status and pause button label\n"
"    const ps=document.getElementById('playStatus');\n"
"    const pb=document.getElementById('pauseBtn');\n"
"    if(s.playState==='playing'){\n"
"      ps.textContent='Status: ▶ Playing track '+s.playTrack;\n"
"      ps.style.color='#10B981';\n"
"      pb.textContent='⏸ Pause';\n"
"      pb.disabled=false;\n"
"    } else if(s.playState==='paused'){\n"
"      ps.textContent='Status: ⏸ Paused on track '+s.playTrack;\n"
"      ps.style.color='#F59E0B';\n"
"      pb.textContent='▶ Resume';\n"
"      pb.disabled=false;\n"
"    } else {\n"
"      ps.textContent='Status: idle';\n"
"      ps.style.color='#94A3B8';\n"
"      pb.textContent='⏸ Pause';\n"
"      pb.disabled=true;\n"
"    }\n"
"  }catch(e){\n"
"    document.getElementById('connStatus').textContent='⚠ Connection lost';\n"
"  }\n"
"}\n"
"\n"
"async function loadSchedule(){\n"
"  try{\n"
"    const r=await fetch('/api/schedule'); schedule=await r.json();\n"
"    renderSch();\n"
"  }catch(e){ toast('Failed to load schedule',1); }\n"
"}\n"
"\n"
"function renderSch(){\n"
"  const tb=document.getElementById('schTable'); tb.innerHTML='';\n"
"  if(!schedule.length){\n"
"    tb.innerHTML='<tr><td colspan=\"4\" class=\"center\" style=\"color:#64748B;padding:18px\">No bells scheduled</td></tr>';\n"
"    return;\n"
"  }\n"
"  schedule.forEach((e,i)=>{\n"
"    const tr=document.createElement('tr');\n"
"    tr.innerHTML=`\n"
"      <td><input type=\"time\" value=\"${pad(e.hh)}:${pad(e.mm)}\" onchange=\"updTime(${i},this.value)\"></td>\n"
"      <td><input type=\"number\" min=\"1\" max=\"999\" value=\"${e.track}\" onchange=\"schedule[${i}].track=parseInt(this.value)\" style=\"width:60px\"></td>\n"
"      <td><input type=\"text\" value=\"${e.label}\" onchange=\"schedule[${i}].label=this.value\" maxlength=\"13\"></td>\n"
"      <td class=\"actions\"><button class=\"warn\" onclick=\"delRow(${i})\">×</button></td>`;\n"
"    tb.appendChild(tr);\n"
"  });\n"
"}\n"
"\n"
"function pad(n){return String(n).padStart(2,'0');}\n"
"function updTime(i,v){const[h,m]=v.split(':');schedule[i].hh=parseInt(h);schedule[i].mm=parseInt(m);}\n"
"function addRow(){schedule.push({hh:8,mm:0,track:1,label:'New Bell'});renderSch();}\n"
"function delRow(i){if(confirm('Delete this bell?')){schedule.splice(i,1);renderSch();}}\n"
"\n"
"async function saveSch(){\n"
"  try{\n"
"    const r=await fetch('/api/schedule',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(schedule)});\n"
"    if(r.ok){toast('✓ Schedule saved');loadStatus();}\n"
"    else toast('Save failed',1);\n"
"  }catch(e){toast('Save error',1);}\n"
"}\n"
"\n"
"async function play(){\n"
"  const t=parseInt(document.getElementById('trackNum').value);\n"
"  await fetch('/api/play',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({track:t})});\n"
"  toast('▶ Playing track '+t);\n"
"}\n"
"\n"
"async function stopBell(){\n"
"  await fetch('/api/stop',{method:'POST'});\n"
"  toast('■ Stopped');\n"
"}\n"
"\n"
"async function pauseToggle(){\n"
"  const r=await fetch('/api/pause',{method:'POST'});\n"
"  const j=await r.json();\n"
"  if(j.state==='paused')      toast('⏸ Paused');\n"
"  else if(j.state==='playing') toast('▶ Resumed');\n"
"  else                         toast('Nothing to pause',1);\n"
"}\n"
"\n"
"let volTimer;\n"
"async function setVol(v){\n"
"  document.getElementById('volVal').textContent=v;\n"
"  clearTimeout(volTimer);\n"
"  volTimer=setTimeout(async()=>{\n"
"    await fetch('/api/volume',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({vol:parseInt(v)})});\n"
"  },150);\n"
"}\n"
"\n"
"async function syncTime(){\n"
"  const d=new Date();\n"
"  const body={y:d.getFullYear(),mo:d.getMonth()+1,d:d.getDate(),h:d.getHours(),mi:d.getMinutes()};\n"
"  const r=await fetch('/api/time',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});\n"
"  if(r.ok){toast('✓ Time synced');loadStatus();} else toast('Sync failed',1);\n"
"}\n"
"\n"
"function updMyTime(){\n"
"  const d=new Date();\n"
"  document.getElementById('myTime').textContent=d.toLocaleString();\n"
"}\n"
"\n"
"async function loadFiles(){\n"
"  try{\n"
"    const r=await fetch('/api/files');\n"
"    const files=await r.json();\n"
"    const d=document.getElementById('fileList');\n"
"    d.innerHTML='';\n"
"    if(!files.length){\n"
"      d.innerHTML='<em style=\"color:#64748B\">No CSV files found on SD card</em>';\n"
"      return;\n"
"    }\n"
"    files.forEach(f=>{\n"
"      const row=document.createElement('div');\n"
"      row.style.cssText='display:flex;align-items:center;gap:8px;padding:7px 0;border-bottom:1px solid #334155';\n"
"      const act=f.active?'<span style=\"background:#064E3B;color:#6EE7B7;padding:2px 8px;border-radius:99px;font-size:11px;font-weight:500\">Active</span>':'';\n"
"      const kb=(f.size/1024).toFixed(1)+'KB';\n"
"      const btn=f.active\n"
"        ?'<button disabled style=\"padding:5px 10px;font-size:12px;background:#1E293B;color:#64748B;border:1px solid #334155;border-radius:5px\">Loaded</button>'\n"
"        :'<button onclick=\"loadFile(\\'' + f.name + '\\')\" style=\"padding:5px 10px;font-size:12px;background:#3B82F6;color:white;border:0;border-radius:5px;cursor:pointer\">Load</button>';\n"
"      row.innerHTML='<span style=\"flex:1;font-family:monospace;font-size:12px;color:#E2E8F0\">'+f.name+'</span>'\n"
"        +'<span style=\"color:#64748B;font-size:11px\">'+kb+'</span>'\n"
"        +act+btn;\n"
"      d.appendChild(row);\n"
"    });\n"
"  }catch(e){\n"
"    document.getElementById('fileList').innerHTML='<em style=\"color:#EF4444\">Error reading SD card</em>';\n"
"  }\n"
"}\n"
"\n"
"async function loadFile(path){\n"
"  if(!confirm('Load '+path+' as the active schedule?')) return;\n"
"  try{\n"
"    const r=await fetch('/api/loadfile',{\n"
"      method:'POST',\n"
"      headers:{'Content-Type':'application/json'},\n"
"      body:JSON.stringify({file:path})\n"
"    });\n"
"    if(r.ok){\n"
"      const j=await r.json();\n"
"      toast('Loaded '+j.loaded+' bells from '+path);\n"
"      loadFiles(); loadSchedule(); loadStatus();\n"
"    } else { toast('Failed to load '+path,1); }\n"
"  }catch(e){ toast('Error: '+e,1); }\n"
"}\n"
"\n"
"// ── Day Schedule Map ─────────────────────────────────────────────\n"
"let dayMapData = [];\n"
"let csvFileList = [];\n"
"\n"
"async function loadDayMap() {\n"
"  try {\n"
"    // Fetch day map and file list in parallel\n"
"    const [dm, fl] = await Promise.all([\n"
"      fetch('/api/daymap').then(r => r.json()),\n"
"      fetch('/api/files').then(r => r.json())\n"
"    ]);\n"
"    dayMapData = dm;\n"
"    csvFileList = fl;\n"
"    const tb = document.getElementById('dayTable');\n"
"    tb.innerHTML = '';\n"
"    const days = ['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];\n"
"    days.forEach(day => {\n"
"      const entry = dm.find(x => x.day === day) || { day, file: '' };\n"
"      // Build <select> options from available CSV files\n"
"      const opts = fl.map(f =>\n"
"        `<option value=\"${f.name}\" ${f.name === entry.file ? 'selected' : ''}>${f.name}</option>`\n"
"      ).join('');\n"
"      const isToday = (new Date().getDay() === days.indexOf(day));\n"
"      const badge = isToday ? ' <span style=\"background:#1E3A5F;color:#60A5FA;padding:1px 6px;border-radius:99px;font-size:10px\">Today</span>' : '';\n"
"      const tr = document.createElement('tr');\n"
"      tr.innerHTML =\n"
"        `<td style=\"font-weight:500\">${day}${badge}</td>`\n"
"        + `<td><select id=\"dm_${day}\" style=\"width:100%;background:#0F172A;color:#E2E8F0;border:1px solid #475569;padding:5px;border-radius:5px;font-size:13px\">`\n"
"        + `<option value=\"\">-- No override --</option>${opts}</select></td>`;\n"
"      tb.appendChild(tr);\n"
"    });\n"
"  } catch(e) {\n"
"    document.getElementById('dayTable').innerHTML =\n"
"      '<tr><td colspan=\"2\" style=\"color:#EF4444;text-align:center\">Error loading day map</td></tr>';\n"
"  }\n"
"}\n"
"\n"
"async function saveDayMap() {\n"
"  const days = ['Sun','Mon','Tue','Wed','Thu','Fri','Sat'];\n"
"  const payload = days.map(d => ({\n"
"    day: d,\n"
"    file: (document.getElementById('dm_' + d) || { value: '' }).value\n"
"  }));\n"
"  try {\n"
"    const r = await fetch('/api/daymap', {\n"
"      method: 'POST',\n"
"      headers: { 'Content-Type': 'application/json' },\n"
"      body: JSON.stringify(payload)\n"
"    });\n"
"    if (r.ok) {\n"
"      toast('&#128197; Day map saved');\n"
"      loadStatus(); loadSchedule(); loadDayMap();\n"
"    } else { toast('Save failed', 1); }\n"
"  } catch(e) { toast('Error: ' + e, 1); }\n"
"}\n"
"\n"
"loadStatus();loadSchedule();loadFiles();loadDayMap();updMyTime();\n"
"setInterval(loadStatus,2000);\n"
"setInterval(loadFiles,8000);\n"
"setInterval(updMyTime,1000);\n"
"</script>\n"
"</body>\n"
"</html>\n";

// ── WiFi connection with AP fallback ─────────────────────────────────
void wifiSetup() {
  oled.clearDisplay(); oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0,0); oled.println(F("WiFi: connecting..."));
  oled.setCursor(0,12); oled.print(F("SSID: "));
  oled.println(WIFI_SSID);
  oled.display();

  Serial.print(F("WiFi: Connecting to "));
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  uint32_t start = millis();
  int dots = 0;
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    delay(500);
    Serial.print('.');
    oled.setCursor(dots*6, 24);
    oled.print('.');
    oled.display();
    dots++; if (dots > 20) dots = 0;
  }

  if (WiFi.status() == WL_CONNECTED) {
    apMode = false;
    deviceIP = WiFi.localIP().toString();
    Serial.print(F("\nWiFi STA OK: "));
    Serial.println(deviceIP);
    if (MDNS.begin("schoolbell")) {
      Serial.println(F("mDNS: http://schoolbell.local"));
    }
    oled.clearDisplay();
    oled.setCursor(0,0); oled.println(F("WiFi connected!"));
    oled.setCursor(0,16); oled.print(F("IP: ")); oled.println(deviceIP);
    oled.setCursor(0,32); oled.println(F("Open in browser:"));
    oled.setCursor(0,44); oled.print(F("http://")); oled.println(deviceIP);
    oled.display();
    delay(2500);
  } else {
    // Fallback to AP mode
    Serial.println(F("\nWiFi STA failed — starting AP"));
    WiFi.disconnect(true);
    WiFi.mode(WIFI_AP);
    WiFi.softAP(AP_SSID, AP_PASS);
    delay(500);
    apMode = true;
    deviceIP = WiFi.softAPIP().toString();
    if (MDNS.begin("schoolbell")) {
      Serial.println(F("mDNS AP: http://schoolbell.local"));
    }
    Serial.print(F("AP started: "));
    Serial.print(AP_SSID); Serial.print(F(" / IP: "));
    Serial.println(deviceIP);
    oled.clearDisplay();
    oled.setCursor(0,0);  oled.println(F("STA failed — AP mode"));
    oled.setCursor(0,12); oled.print(F("SSID: ")); oled.println(AP_SSID);
    oled.setCursor(0,22); oled.print(F("Pass: ")); oled.println(AP_PASS);
    oled.setCursor(0,36); oled.print(F("URL: http://"));
    oled.setCursor(0,46); oled.println(deviceIP);
    oled.display();
    delay(3500);
  }
}

// ── HTTP handlers ────────────────────────────────────────────────────


void handleDayMapGet() {
  StaticJsonDocument<512> doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i=0;i<7;i++) {
    JsonObject o = arr.createNestedObject();
    o["day"]  = DAY_ABBR[i];
    o["file"] = dayMap[i];
  }
  String out; serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handleDayMapPost() {
  if (!server.hasArg("plain")) { server.send(400,"text/plain","no body"); return; }
  StaticJsonDocument<512> doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400,"text/plain","bad json"); return;
  }
  JsonArray arr = doc.as<JsonArray>();
  for (JsonObject o : arr) {
    const char* day  = o["day"]  | "";
    const char* file = o["file"] | "";
    for (int i=0;i<7;i++) {
      if (String(day).equalsIgnoreCase(DAY_ABBR[i])) {
        dayMap[i] = String(file);
        break;
      }
    }
  }
  dayMapSave();
  // Re-apply today if changed
  if (rtcOk) {
    uint8_t d = rtc.now().dayOfTheWeek();
    if (dayMap[d].length() && SD.exists(dayMap[d].c_str()))
      schLoad(dayMap[d].c_str());
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleFiles() {
  // Return JSON list of all .csv files on the SD root
  StaticJsonDocument<1024> doc;
  JsonArray arr = doc.to<JsonArray>();
  File root = SD.open("/");
  if (root) {
    File entry = root.openNextFile();
    while (entry) {
      String name = String(entry.name());
      // Only include .csv files (case-insensitive)
      String lower = name; lower.toLowerCase();
      if (!entry.isDirectory() && lower.endsWith(".csv")) {
        JsonObject obj = arr.createNestedObject();
        // Ensure leading slash
        String path = name.startsWith("/") ? name : "/" + name;
        obj["name"] = path;
        obj["active"] = (path == activeFile);
        obj["size"] = entry.size();
      }
      entry.close();
      entry = root.openNextFile();
    }
    root.close();
  }
  String out; serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handleLoadFile() {
  // Load a different CSV as the active schedule
  if (!server.hasArg("plain")) { server.send(400,"text/plain","no body"); return; }
  StaticJsonDocument<128> doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400,"text/plain","bad json"); return;
  }
  const char* path = doc["file"] | "";
  if (strlen(path) == 0) { server.send(400,"text/plain","no file"); return; }
  if (!SD.exists(path)) { server.send(404,"text/plain","file not found"); return; }
  schLoad(path);
  StaticJsonDocument<64> resp;
  resp["ok"] = true;
  resp["file"] = activeFile;
  resp["loaded"] = nSch;
  String out; serializeJson(resp, out);
  server.send(200, "application/json", out);
}

void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

void handleStatus() {
  StaticJsonDocument<512> doc;
  DateTime n = rtcOk ? rtc.now() : DateTime(2026,1,1,0,0,0);
  char tb[12], db[24];
  snprintf(tb, sizeof(tb), "%2d:%02d %s", h12(n.hour()), n.minute(), ap(n.hour()));
  snprintf(db, sizeof(db), "%s, %s %d %d",
    DNM[n.dayOfTheWeek()], MNM[n.month()], n.day(), n.year());
  doc["time12"]    = tb;
  doc["dateFull"]  = db;
  doc["rtc"]       = rtcOk;
  doc["sd"]        = SD.cardType() != CARD_NONE;
  doc["df"]        = dfOk;
  doc["tracks"]    = nTracks;
  doc["volume"]    = curVol;
  doc["schedCount"]= nSch;
  doc["network"]   = apMode ? AP_SSID : WIFI_SSID;
  doc["ip"]        = deviceIP;
  doc["activeFile"] = activeFile;
  // day map summary
  JsonArray dm = doc.createNestedArray("dayMap");
  for (int i=0;i<7;i++) {
    JsonObject o = dm.createNestedObject();
    o["day"]  = DAY_ABBR[i];
    o["file"] = dayMap[i];
  }
  doc["playState"] = (pState == PS_PLAY) ? "playing"
                   : (pState == PS_PAUSE) ? "paused" : "idle";
  doc["playTrack"] = pTrack;

  if (nSch > 0) {
    int idx = nextBell(n.hour(), n.minute());
    if (idx >= 0) {
      char nbt[9]; fmt12(nbt, sch[idx].hh, sch[idx].mm);
      JsonObject nb = doc.createNestedObject("nextBell");
      nb["time"]  = nbt;
      nb["track"] = sch[idx].track;
      nb["label"] = sch[idx].lbl;
    }
  }

  String out; serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handleScheduleGet() {
  StaticJsonDocument<2048> doc;
  JsonArray arr = doc.to<JsonArray>();
  for (int i = 0; i < nSch; i++) {
    JsonObject e = arr.createNestedObject();
    e["hh"]    = sch[i].hh;
    e["mm"]    = sch[i].mm;
    e["track"] = sch[i].track;
    e["label"] = sch[i].lbl;
  }
  String out; serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handleSchedulePost() {
  if (!server.hasArg("plain")) { server.send(400, "text/plain", "no body"); return; }
  StaticJsonDocument<2048> doc;
  DeserializationError err = deserializeJson(doc, server.arg("plain"));
  if (err) { server.send(400, "text/plain", "bad json"); return; }

  JsonArray arr = doc.as<JsonArray>();
  nSch = 0;
  for (JsonObject e : arr) {
    if (nSch >= MAX_SCH) break;
    Bell& b = sch[nSch];
    b.hh    = e["hh"]    | 0;
    b.mm    = e["mm"]    | 0;
    b.track = e["track"] | 1;
    const char* lbl = e["label"] | "Bell";
    strncpy(b.lbl, lbl, LBL_LEN-1); b.lbl[LBL_LEN-1] = 0;
    b.on = true;
    if (b.hh > 23 || b.mm > 59 || b.track < 1 || b.track > 99) continue;
    nSch++;
  }
  schSave(); schLoad();
  server.send(200, "application/json", "{\"ok\":true}");
}

void handlePlay() {
  StaticJsonDocument<64> doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "text/plain", "bad json"); return;
  }
  int t = doc["track"] | 1;
  if (dfOk) { dfPlay(t); pTrack = t; pState = PS_PLAY; }
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleStop() {
  if (dfOk) { dfStop(); pState = PS_IDLE; pTrack = 0; }
  server.send(200, "application/json", "{\"ok\":true}");
}

void handlePause() {
  // Toggle pause/resume based on current state
  if (dfOk) {
    if (pState == PS_PLAY)       { dfPause();  pState = PS_PAUSE; }
    else if (pState == PS_PAUSE) { dfResume(); pState = PS_PLAY;  }
    // If idle, do nothing — nothing to pause
  }
  StaticJsonDocument<64> doc;
  doc["ok"] = true;
  doc["state"] = (pState == PS_PLAY) ? "playing"
               : (pState == PS_PAUSE) ? "paused" : "idle";
  String out; serializeJson(doc, out);
  server.send(200, "application/json", out);
}

void handleVolume() {
  StaticJsonDocument<64> doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "text/plain", "bad json"); return;
  }
  int v = doc["vol"] | curVol;
  v = constrain(v, 0, 30);
  curVol = v;
  if (dfOk) dfVol(v);
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleTime() {
  StaticJsonDocument<128> doc;
  if (deserializeJson(doc, server.arg("plain"))) {
    server.send(400, "text/plain", "bad json"); return;
  }
  if (rtcOk) {
    rtc.adjust(DateTime(
      doc["y"]  | 2026, doc["mo"] | 1, doc["d"]  | 1,
      doc["h"]  | 0,    doc["mi"] | 0, 0));
  }
  server.send(200, "application/json", "{\"ok\":true}");
}

void handleNotFound() {
  server.send(404, "text/plain", "Not Found");
}


// ════════════════════════════════════════════════════════════════════
//  CONVEX IoT FUNCTIONS
// ════════════════════════════════════════════════════════════════════

// ── POST JSON to a Convex HTTP action ────────────────────────────────
String cvPost(const char* endpoint, String json) {
  if (WiFi.status() != WL_CONNECTED) return "";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String(CONVEX_SITE_URL) + endpoint;
  http.begin(client, url);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(json);
  String resp = (code > 0) ? http.getString() : "";
  http.end();
  return resp;
}

// ── GET from a Convex HTTP action ────────────────────────────────────
String cvGet(const char* endpoint) {
  if (WiFi.status() != WL_CONNECTED) return "";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  String url = String(CONVEX_SITE_URL) + endpoint;
  http.begin(client, url);
  http.GET();
  String resp = http.getString();
  http.end();
  return resp;
}

// ── Push status to Convex ─────────────────────────────────────────────
void cvPushStatus() {
  DateTime n = rtcOk ? rtc.now() : DateTime(2026,1,1,0,0,0);
  char tb[12], db[24];
  snprintf(tb, sizeof(tb), "%2d:%02d %s", h12(n.hour()), n.minute(), ap(n.hour()));
  snprintf(db, sizeof(db), "%s, %s %d %d",
    DNM[n.dayOfTheWeek()], MNM[n.month()], n.day(), n.year());

  StaticJsonDocument<512> doc;
  doc["time12"]     = tb;
  doc["dateFull"]   = db;
  doc["rtc"]        = rtcOk;
  doc["sd"]         = SD.cardType() != CARD_NONE;
  doc["df"]         = dfOk;
  doc["tracks"]     = nTracks;
  doc["volume"]     = curVol;
  doc["schedCount"] = nSch;
  doc["activeFile"] = activeFile;
  doc["playState"]  = (pState==PS_PLAY)?"playing":(pState==PS_PAUSE)?"paused":"idle";
  doc["playTrack"]  = pTrack;
  doc["ip"]         = deviceIP;
  doc["network"]    = apMode ? AP_SSID : WIFI_SSID;

  if (nSch > 0) {
    int idx = nextBell(n.hour(), n.minute());
    if (idx >= 0) {
      char nbt[9]; fmt12(nbt, sch[idx].hh, sch[idx].mm);
      doc["nextBellTime"]  = nbt;
      doc["nextBellTrack"] = sch[idx].track;
      doc["nextBellLabel"] = sch[idx].lbl;
    }
  }

  String out; serializeJson(doc, out);
  cvPost(CV_PUSH_STATUS, out);
}

// ── Push schedule to Convex ───────────────────────────────────────────
void cvPushSchedule() {
  StaticJsonDocument<2048> doc;
  JsonArray arr = doc.createNestedArray("entries");
  for (int i = 0; i < nSch; i++) {
    JsonObject e = arr.createNestedObject();
    e["hh"]    = sch[i].hh;
    e["mm"]    = sch[i].mm;
    e["track"] = sch[i].track;
    e["label"] = sch[i].lbl;
    e["order"] = i;
  }
  String out; serializeJson(doc, out);
  cvPost(CV_PUSH_SCHEDULE, out);
}

// ── Push day map to Convex ────────────────────────────────────────────
void cvPushDayMap() {
  StaticJsonDocument<512> doc;
  JsonArray arr = doc.createNestedArray("entries");
  for (int i = 0; i < 7; i++) {
    JsonObject o = arr.createNestedObject();
    o["day"]  = DAY_ABBR[i];
    o["file"] = dayMap[i];
  }
  String out; serializeJson(doc, out);
  cvPost(CV_PUSH_DAYMAP, out);
}

// ── Push file list to Convex ──────────────────────────────────────────
void cvPushFiles() {
  StaticJsonDocument<1024> doc;
  JsonArray arr = doc.createNestedArray("entries");

  // Retry SD open up to 3 times
  File root;
  for (int i = 0; i < 3; i++) {
    root = SD.open("/");
    if (root) break;
    delay(100);
  }

  if (root) {
    File entry = root.openNextFile();
    while (entry) {
      String name = String(entry.name());
      String lower = name; lower.toLowerCase();
      if (!entry.isDirectory() && lower.endsWith(".csv")) {
        JsonObject obj = arr.createNestedObject();
        // Always normalize to /filename.csv
        String path = name.startsWith("/") ? name : "/" + name;
        obj["name"]   = path;
        obj["active"] = (path == activeFile);
        obj["size"]   = (int)entry.size();
        Serial.print(F("SD file: ")); Serial.println(path);
      }
      entry.close();
      entry = root.openNextFile();
    }
    root.close();
  } else {
    Serial.println(F("cvPushFiles: SD root open failed"));
  }
  String out; serializeJson(doc, out);
  cvPost(CV_PUSH_FILES, out);
}

// ── Log a bell ring to Convex history ────────────────────────────────
void cvLogHistory(int track, const char* label, bool manual) {
  DateTime n = rtcOk ? rtc.now() : DateTime(2026,1,1,0,0,0);
  char tb[12], db[24];
  snprintf(tb, sizeof(tb), "%2d:%02d %s", h12(n.hour()), n.minute(), ap(n.hour()));
  snprintf(db, sizeof(db), "%s, %s %d %d",
    DNM[n.dayOfTheWeek()], MNM[n.month()], n.day(), n.year());
  StaticJsonDocument<256> doc;
  doc["time"]        = tb;
  doc["date"]        = db;
  doc["track"]       = track;
  doc["label"]       = label;
  doc["triggeredBy"] = manual ? "manual" : "schedule";
  String out; serializeJson(doc, out);
  cvPost(CV_LOG_HISTORY, out);
}

// ── Poll Convex for pending commands and execute ───────────────────────
void cvCheckCommands() {
  String raw = cvGet(CV_GET_CMD);
  if (raw.length() < 5 || raw == "null") return;

  StaticJsonDocument<2048> doc;
  if (deserializeJson(doc, raw)) return;

  const char* id  = doc["_id"]  | "";
  const char* cmd = doc["cmd"]  | "";
  const char* pay = doc["payload"] | "{}";

  StaticJsonDocument<1024> p;
  deserializeJson(p, pay);

  if (strcmp(cmd, "play") == 0) {
    int t = p["track"] | 1;
    if (dfOk) { dfPlay(t); pTrack = t; pState = PS_PLAY; }
    cvLogHistory(t, "Manual", true);

  } else if (strcmp(cmd, "stop") == 0) {
    if (dfOk) { dfStop(); pState = PS_IDLE; pTrack = 0; }

  } else if (strcmp(cmd, "pause") == 0) {
    if (dfOk) {
      if      (pState == PS_PLAY)  { dfPause();  pState = PS_PAUSE; }
      else if (pState == PS_PAUSE) { dfResume(); pState = PS_PLAY;  }
    }

  } else if (strcmp(cmd, "volume") == 0) {
    int v = constrain((int)(p["vol"] | curVol), 0, 30);
    curVol = v; if (dfOk) dfVol(v);

  } else if (strcmp(cmd, "time") == 0) {
    if (rtcOk) rtc.adjust(DateTime(
      p["y"]|2026, p["mo"]|1, p["d"]|1, p["h"]|0, p["mi"]|0, 0));

  } else if (strcmp(cmd, "schedule") == 0) {
    JsonArray arr = p.as<JsonArray>();
    nSch = 0;
    for (JsonObject e : arr) {
      if (nSch >= MAX_SCH) break;
      Bell& b = sch[nSch];
      b.hh = e["hh"]|0; b.mm = e["mm"]|0; b.track = e["track"]|1;
      const char* lbl = e["label"]|"Bell";
      strncpy(b.lbl, lbl, LBL_LEN-1); b.lbl[LBL_LEN-1]=0;
      b.on = true;
      if (b.hh>23||b.mm>59||b.track<1) continue;
      nSch++;
    }
    schSave(); schLoad(); cvPushSchedule();

  } else if (strcmp(cmd, "loadfile") == 0) {
    const char* rawPath = p["file"] | "";
    if (strlen(rawPath)) {
      String normP = normPath(rawPath);
      Serial.print(F("loadfile cmd: ")); Serial.println(normP);
      // Try with and without leading slash
      bool found = SD.exists(normP.c_str());
      if (!found) {
        // strip leading slash and try again
        String noSlash = normP.substring(1);
        found = SD.exists(noSlash.c_str());
        if (found) normP = noSlash;
      }
      if (found) {
        schLoad(normP.c_str());
        delay(100);
        cvPushSchedule();
        delay(100);
        cvPushFiles();
      } else {
        Serial.print(F("loadfile: not found: ")); Serial.println(normP);
        // Still push files so dashboard stays updated
        cvPushFiles();
      }
    }

  } else if (strcmp(cmd, "daymap") == 0) {
    JsonArray arr = p.as<JsonArray>();
    for (JsonObject o : arr) {
      const char* day  = o["day"]  | "";
      const char* file = o["file"] | "";
      for (int i = 0; i < 7; i++) {
        if (String(day).equalsIgnoreCase(DAY_ABBR[i])) { dayMap[i]=String(file); break; }
      }
    }
    dayMapSave(); cvPushDayMap();
  }

  // Mark command as executed
  StaticJsonDocument<64> done;
  done["id"] = id;
  String doneStr; serializeJson(done, doneStr);
  cvPost(CV_MARK_DONE, doneStr);

  cvPushStatus();
  draw();
}

void webSetup() {
  server.on("/",              HTTP_GET,  handleRoot);
  server.on("/api/status",    HTTP_GET,  handleStatus);
  server.on("/api/daymap",    HTTP_GET,  handleDayMapGet);
  server.on("/api/daymap",    HTTP_POST, handleDayMapPost);
  server.on("/api/files",     HTTP_GET,  handleFiles);
  server.on("/api/loadfile",  HTTP_POST, handleLoadFile);
  server.on("/api/schedule",  HTTP_GET,  handleScheduleGet);
  server.on("/api/schedule",  HTTP_POST, handleSchedulePost);
  server.on("/api/play",      HTTP_POST, handlePlay);
  server.on("/api/pause",     HTTP_POST, handlePause);
  server.on("/api/stop",      HTTP_POST, handleStop);
  server.on("/api/volume",    HTTP_POST, handleVolume);
  server.on("/api/time",      HTTP_POST, handleTime);
  server.onNotFound(handleNotFound);
  server.enableCORS(true);
  server.begin();
  Serial.println(F("Web server running on port 80"));
}

void setup() {
  Serial.begin(115200); delay(300);
  Serial.println(F("=== School Bell v3 ==="));

  for (int i=0;i<N_BTNS;i++) pinMode(BPIN[i],INPUT_PULLUP);

  Wire.begin(PIN_I2C_SDA,PIN_I2C_SCL);
  if (!oled.begin(SSD1306_SWITCHCAPVCC,0x3C)) Serial.println(F("OLED fail"));
  oled.clearDisplay(); oled.setTextColor(SSD1306_WHITE);
  oled.setTextSize(1);
  oled.setCursor(0,0); oled.println(F("School Bell v3"));
  oled.setCursor(0,10); oled.println(F("Initialising..."));
  oled.display();

  if (rtc.begin(&Wire)) {
    rtcOk=true;
    if (rtc.lostPower()) rtc.adjust(DateTime(2026,4,26,7,0,0));
    Serial.println(F("RTC OK"));
  } else Serial.println(F("RTC FAIL"));

  SPI.begin(PIN_SD_SCK,PIN_SD_MISO,PIN_SD_MOSI,PIN_SD_CS);
  if (SD.begin(PIN_SD_CS)) { Serial.println(F("SD OK")); schLoad(); }
  else Serial.println(F("SD FAIL"));

  dfs.begin(9600,SERIAL_8N1,PIN_DF_RX,PIN_DF_TX);
  delay(1500); dfDrain();
  if (dfp.begin(dfs,false,false)) {
    dfOk=true; delay(200);
    dfp.volume(curVol); delay(100);
    nTracks=dfp.readFileCounts(); delay(100);
    if (nTracks<1||nTracks>255) nTracks=0;
    Serial.print(F("DFP OK tracks=")); Serial.println(nTracks);
  } else Serial.println(F("DFP FAIL"));

  if (nTracks>0) browSel=1;

  dayMapLoad();
  checkDaySwitch();  // load today's mapped schedule on boot

  // ── WiFi + Web server ──────────────────────────────────────────────
  wifiSetup();
  webSetup();

  // Initial Convex push on boot
  cvPushStatus();
  cvPushSchedule();
  cvPushDayMap();
  cvPushFiles();

  draw();
}

// ════════════════════════════════════════════════════════════════════
//  LOOP
// ════════════════════════════════════════════════════════════════════
uint32_t clkTick=0;

void loop() {
  server.handleClient();
  checkDaySwitch();

  // ── Convex: push status every 3 sec, files every 15 sec ────────────
  static uint8_t cvFileCounter = 0;
  if (millis() - cvStatusTick >= 3000) {
    cvStatusTick = millis();
    cvPushStatus();
    // Push file list every 5th status push (~15 sec)
    if (++cvFileCounter >= 5) {
      cvFileCounter = 0;
      cvPushFiles();
    }
  }
  // ── Convex: check for commands every 1 sec ──────────────────────────
  if (millis() - cvCmdTick >= 1000) {
    cvCmdTick = millis();
    cvCheckCommands();
  }  // auto-switch schedule at day change
  readButtons();
  bool rd=false;

  // Always: bell check + end-of-track detect
  checkBells();
  if (pState==PS_PLAY&&dfOk&&dfp.available())
    if (dfp.readType()==DFPlayerPlayFinished) { pState=PS_IDLE; pTrack=0; rd=true; }

  // Clock auto-refresh
  if (scr==SCR_CLOCK&&millis()-clkTick>=1000) { clkTick=millis(); rd=true; }

  // Global: TEST plays/pauses from any screen
  if (bJP[B_TEST]) {
    if      (pState==PS_IDLE&&nTracks>0) { dfPlay(browSel); pTrack=browSel; pState=PS_PLAY; rd=true; }
    else if (pState==PS_PLAY)            { dfPause(); pState=PS_PAUSE; rd=true; }
    else if (pState==PS_PAUSE)           { dfResume(); pState=PS_PLAY; rd=true; }
  }

  // ── SCR_CLOCK ────────────────────────────────────────────────────
  if (scr==SCR_CLOCK) {
    if (bJP[B_OK])   { goTo(SCR_MENU); menuSel=0; rd=true;
                       // Clear all button flags so the new screen does not
                       // immediately consume this same OK press
                       for (int i=0;i<N_BTNS;i++) bJP[i]=false;
                       draw(); return; }
    if (bJP[B_BACK]&&pState!=PS_IDLE) { dfStop(); pState=PS_IDLE; pTrack=0; rd=true; }
    if (bJP[B_UP]  &&nSch>0) { clkScroll=(clkScroll-1+nSch)%nSch; rd=true; }
    if (bJP[B_DOWN]&&nSch>0) { clkScroll=(clkScroll+1)%nSch;      rd=true; }
  }

  // ── SCR_MENU ─────────────────────────────────────────────────────
  if (scr==SCR_MENU) {
    if (bJP[B_UP])   { menuSel=(menuSel-1+N_MENU)%N_MENU; rd=true; }
    if (bJP[B_DOWN]) { menuSel=(menuSel+1)%N_MENU;        rd=true; }
    if (bJP[B_BACK]) { goTo(SCR_CLOCK); rd=true; }
    if (bJP[B_OK]) {
      AppScr tgt = MENU[menuSel].target;
      if (tgt==SCR_CLOCK) { goTo(SCR_CLOCK); }
      else if (tgt==SCR_DATETIME) {
        DateTime n=rtcOk?rtc.now():DateTime(2026,1,1,7,0,0);
        dte={n.year(),n.month(),n.day(),n.hour(),n.minute()}; dteFld=0;
        goTo(SCR_DATETIME);
      }
      else if (tgt==SCR_SCHEDULE) { schSel=0; goTo(SCR_SCHEDULE); }
      else if (tgt==SCR_MUSIC)    { goTo(SCR_MUSIC); }
      else if (tgt==SCR_VOLUME)   { volEdit=false; goTo(SCR_VOLUME); }
      else if (tgt==SCR_SETTINGS) { goTo(SCR_SETTINGS); }
      // Clear flags and draw immediately — prevents the new screen
      // from consuming this same OK press in the same loop iteration
      for (int i=0;i<N_BTNS;i++) bJP[i]=false;
      draw(); return;
    }
  }

  // ── SCR_DATETIME ─────────────────────────────────────────────────
  if (scr==SCR_DATETIME) {
    if (bJP[B_BACK]) {
      if (dteFld>0) { dteFld--; rd=true; }
      else          { goTo(SCR_MENU); rd=true; }
    }
    if (bJP[B_OK]) {
      if (dteFld<4) { dteFld++; rd=true; }
      else {
        if (rtcOk) rtc.adjust(DateTime(dte.yr,dte.mo,dte.dy,dte.hh,dte.mm,0));
        Serial.println(F("RTC saved")); goTo(SCR_MENU); rd=true;
      }
    }
    if (bJP[B_UP]) {
      switch(dteFld) {
        case 0: dte.yr++; if(dte.yr>2099)dte.yr=2024; break;
        case 1: dte.mo++; if(dte.mo>12)dte.mo=1;      break;
        case 2: dte.dy++; if(dte.dy>31)dte.dy=1;      break;
        case 3: dte.hh=(dte.hh+1)%24;                 break;
        case 4: dte.mm=(dte.mm+1)%60;                 break;
      } rd=true;
    }
    if (bJP[B_DOWN]) {
      switch(dteFld) {
        case 0: dte.yr--; if(dte.yr<2024)dte.yr=2099; break;
        case 1: dte.mo--; if(dte.mo<1)dte.mo=12;      break;
        case 2: dte.dy--; if(dte.dy<1)dte.dy=31;      break;
        case 3: dte.hh=(dte.hh+23)%24;                break;
        case 4: dte.mm=(dte.mm+59)%60;                break;
      } rd=true;
    }
  }

  // ── SCR_SCHEDULE ─────────────────────────────────────────────────
  if (scr==SCR_SCHEDULE) {
    int tot=nSch+1;
    if (bJP[B_BACK]) { goTo(SCR_MENU); rd=true; }
    if (bJP[B_UP])   { schSel=(schSel-1+tot)%tot; rd=true; }
    if (bJP[B_DOWN]) { schSel=(schSel+1)%tot;     rd=true; }
    if (bJP[B_OK]) {
      if (schSel==nSch) {
        editIdx=-1; editFld=0;
        editBell={8,0,1,true,"Bell"}; 
      } else {
        editIdx=schSel; editFld=0; editBell=sch[editIdx];
      }
      goTo(SCR_SCHED_EDIT); rd=true;
    }
  }

  // ── SCR_SCHED_EDIT ───────────────────────────────────────────────
  if (scr==SCR_SCHED_EDIT) {
    if (bJP[B_BACK]) {
      if (editFld>0) { editFld--; rd=true; }
      else           { goTo(SCR_SCHEDULE); rd=true; }
    }
    if (bJP[B_OK]) {
      if (editFld<3) { editFld++; rd=true; }
      else {
        if (editIdx==-1) { if(nSch<MAX_SCH) sch[nSch++]=editBell; }
        else             { sch[editIdx]=editBell; }
        schSave(); schLoad(); goTo(SCR_SCHEDULE); rd=true;
      }
    }
    if (bJP[B_TEST]&&editFld==3&&editIdx>=0) {
      for(int i=editIdx;i<nSch-1;i++) sch[i]=sch[i+1];
      nSch--; schSave(); goTo(SCR_SCHEDULE); rd=true;
    }
    if (bJP[B_UP]) {
      switch(editFld) {
        case 0: editBell.hh=(editBell.hh+1)%24;                           break;
        case 1: editBell.mm=(editBell.mm+1)%60;                           break;
        case 2: editBell.track=editBell.track<99?editBell.track+1:1;      break;
      } rd=true;
    }
    if (bJP[B_DOWN]) {
      switch(editFld) {
        case 0: editBell.hh=(editBell.hh+23)%24;                          break;
        case 1: editBell.mm=(editBell.mm+59)%60;                          break;
        case 2: editBell.track=editBell.track>1?editBell.track-1:99;      break;
      } rd=true;
    }
  }

  // ── SCR_MUSIC ────────────────────────────────────────────────────
  if (scr==SCR_MUSIC) {
    if (bJP[B_BACK]) {
      if (pState!=PS_IDLE) { dfStop(); pState=PS_IDLE; pTrack=0; }
      goTo(SCR_MENU); rd=true;
    }
    if (bJP[B_OK]&&nTracks>0) {
      dfPlay(browSel); pTrack=browSel; pState=PS_PLAY; rd=true;
    }
    if (bJP[B_UP]&&nTracks>0) {
      browSel=browSel>1?browSel-1:nTracks; rd=true;
    }
    if (bJP[B_DOWN]&&nTracks>0) {
      browSel=browSel<nTracks?browSel+1:1; rd=true;
    }
  }

  // ── SCR_VOLUME ───────────────────────────────────────────────────
  if (scr==SCR_VOLUME) {
    uint32_t now=millis();
    if (!volEdit) {
      if (bJP[B_OK])   { volEdit=true; volHU=volHD=false; rd=true; }
      if (bJP[B_BACK]) { goTo(SCR_MENU); rd=true; }
    } else {
      // UP hold-repeat
      if (bStable[B_UP]) {
        if (!volHU) { volHU=true; volRep=now+VOL_DELAY;
                      curVol=min(30,curVol+1); dfVol(curVol); rd=true; }
        else if (now>=volRep) { volRep=now+VOL_RATE;
                      curVol=min(30,curVol+1); dfVol(curVol); rd=true; }
      } else volHU=false;
      // DOWN hold-repeat
      if (bStable[B_DOWN]) {
        if (!volHD) { volHD=true; volRep=now+VOL_DELAY;
                      curVol=max(0,curVol-1); dfVol(curVol); rd=true; }
        else if (now>=volRep) { volRep=now+VOL_RATE;
                      curVol=max(0,curVol-1); dfVol(curVol); rd=true; }
      } else volHD=false;
      // Confirm
      if (bJP[B_OK]||bJP[B_BACK]) {
        dfVol(curVol); volEdit=false; volHU=volHD=false;
        goTo(SCR_MENU); rd=true;
      }
    }
  }

  // ── SCR_SETTINGS ─────────────────────────────────────────────────
  if (scr==SCR_SETTINGS) {
    if (bJP[B_BACK]) { goTo(SCR_MENU); rd=true; }
  }

  if (rd) draw();
}