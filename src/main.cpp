#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Update.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <esp_system.h>
#include <time.h>
#include "config.h"
#include "tuya_protocol.h"
#include "litter_logic.h"
#include "visit_archive.h"
#include <esp_partition.h>
#include "web_ui.h"
#include "web_home.h"
#include "icons.h"

// UART0/Serial uses the onboard CH340; UART1 on GPIO6/7 serves Tonepie.
HardwareSerial mcu(1);
WebServer server(80);
// Pages send "X-Tonepie-Lang: en" to get English messages; Italian otherwise.
bool english(){ return server.header("X-Tonepie-Lang")=="en"; }
struct Datapoint {
  bool used=false;
  uint8_t id=0,type=0;
  uint16_t len=0;
  uint8_t data[128]{};
  uint32_t seen=0;
};
Datapoint dps[64];
String logs[60];
size_t logHead=0,logCount=0;
uint32_t lastHeartbeat=0,lastHbTx=0,lastInitTx=0,lastNetTx=0,lastWifiTry=0;
uint32_t armSince=0,lastWrite=0,queryDue=0,badDp=0;
bool heard=false,armed=false,mdns=false,wasWifi=false,queryScheduled=false,wrote=false;
enum class Init { Heartbeat, Product, Mode, Ready };
Init initState=Init::Heartbeat;
uint8_t networkReported=255,netTries=0;
bool networkAck=false;
String token,commandIt="Nessun comando inviato",commandEn="No command sent";
struct Pending { bool active=false; uint8_t id=0,type=0; uint32_t value=0,since=0; } pending;
// Home page data: cats, visit history and visits since the last bag change, kept in NVS.
Preferences prefs;
Litter::Settings cats;
Litter::History history;
bool historyStored=true;
struct Flash {
  const esp_partition_t* part;
  bool read(size_t pos,void* data,size_t n){return esp_partition_read(part,pos,data,n)==ESP_OK;}
  bool write(size_t pos,const void* data,size_t n){return esp_partition_write(part,pos,data,n)==ESP_OK;}
  bool erase(size_t pos){return esp_partition_erase_range(part,pos,Archive::SECTOR)==ESP_OK;}
};
Archive::Store<Flash> archive;
Litter::BagQueue bags{};
uint32_t bagSent=0, archiveCursor=0, archiveSent=0;
uint32_t archivePending(){return archive.end()-archiveCursor;}
constexpr uint32_t BAG_WAIT_CLOCK=0x42414731;
Litter::Tracker tracker;
Litter::WeightLog weights,weightScratch;
struct Bin { uint32_t reserved=0,since=0,visits=0; } bin; // layout kept for the data saved by 1.x
uint32_t litterAt=0; // when litter was last topped up
// Tracker start-up: MCU signals received before the clock is known are replayed once it is (or after 30 s),
// so that the saved counter can be compared with today's and the last visit restored first.
struct Signal { uint8_t id; uint32_t value,at; }; // id 0 = query sent
Signal early[24];
uint8_t earlyCount=0;
bool trackerStarted=false;
uint16_t trackerVisitId=0; // visit the tracker's patches refer to
void trackerSignal(uint8_t id,uint32_t value,uint32_t now);
bool kgSeen=false,clockStarted=false,otaAllowed=false,otaOk=false,apOn=false;
String wifiSsid,wifiPassword; // NVS values set from /dev override the ones in config.h
uint32_t wifiSeen=0;
// History server (optional): state and contiguous visit windows go to <url>/api/ingest after changes.
// The POST runs in its own task so a slow or absent server never delays the MCU.
bool syncOn=false,syncDirty=true;
String syncUrl,syncKey,deviceId;
uint32_t syncLastTry=0,syncTryAt=0,syncOkAt=0,syncFails=0,wifiUpAt=0,syncGen=0,syncTaskGen=0;
uint32_t syncRequestId=0,syncResultId=0,syncDurationMs=0,syncFailureAt=0;
int syncFailureCode=0,syncResultCode=0,syncFirstError=0;
uint8_t syncAttempts=0;
int syncErrCode=0; // 0 = none, <0 HTTPClient error, >0 HTTP status
struct DeletedRef { uint16_t id; uint32_t epoch; };
struct DeletedList { uint8_t count; DeletedRef refs[16]; } deleted{}; // reported until the server has seen them; kept in NVS
uint8_t deletedSent=0;
TaskHandle_t syncTask=nullptr;
volatile bool syncBusy=false,syncDone=false;
volatile int syncCode=0;
volatile uint8_t syncWorkerAttempts=0;
volatile uint32_t syncWorkerDurationMs=0;
volatile int syncWorkerFirstError=0;
String syncBody,syncTarget,syncAuth; // owned by the task while syncBusy

bool online() { return heard && uint32_t(millis()-lastHeartbeat)<Config::LINK_TIMEOUT_MS; }
bool isArmed() { return armed && uint32_t(millis()-armSince)<Config::ARM_MS; }
void logLine(const String& message) {
  String line=String(millis())+" ms | "+message;
  if(line.length()>380) line=line.substring(0,380);
  logs[logHead]=line; logHead=(logHead+1)%60; if(logCount<60)++logCount;
  // USB backpressure must never stall MCU service.
  if(Serial && Serial.availableForWrite()>=int(line.length()+2)) Serial.println(line);
}
String hex(const uint8_t* p,size_t n,size_t limit=64) {
  String s; s.reserve(min(n,limit)*3+4);
  for(size_t i=0;i<n && i<limit;i++){char b[4];snprintf(b,sizeof(b),"%02X ",p[i]);s+=b;}
  if(n>limit)s+="...";
  return s;
}
void sendFrame(uint8_t cmd,const uint8_t* p=nullptr,size_t n=0) {
  uint8_t frame[Tuya::MAX_PAYLOAD+7];
  size_t count=Tuya::encode(cmd,p,n,frame,sizeof(frame));
  if(!count)return;
  mcu.write(frame,count);
  if(cmd==0x08)trackerSignal(0,0,millis());
  logLine("TX "+hex(frame,count));
}
bool clockSynced() { return time(nullptr)>1700000000; }
uint32_t epochNow() { return clockSynced()?uint32_t(time(nullptr)):0; }
// Seconds east of UTC at that moment in the configured time zone (newlib's struct tm has no tm_gmtoff).
int32_t utcOffset(uint32_t epoch) {
  time_t t=epoch;struct tm l,g;localtime_r(&t,&l);gmtime_r(&t,&g);
  int32_t days=l.tm_yday-g.tm_yday;if(days>1)days=-1;else if(days<-1)days=1; // across new year
  return days*86400+(l.tm_hour-g.tm_hour)*3600+(l.tm_min-g.tm_min)*60;
}
// Day number of the local calendar day (like epoch / 86400, but midnight is local midnight).
uint16_t localDay(uint32_t epoch) { return epoch?uint16_t((epoch+utcOffset(epoch))/86400):0; }
void saveDeleted() { prefs.putBytes("deleted",&deleted,sizeof(deleted)); }
void saveCats() { prefs.putBytes("cats",&cats,sizeof(cats));syncDirty=true; }
void saveHistory() {
  bool ok=prefs.putBytes("visits",&history,sizeof(history))==sizeof(history);
  if(!ok && historyStored)logLine("Errore: storico non salvato nella memoria locale");
  historyStored=ok;
}
void saveVisits() { saveHistory();prefs.putBytes("bin",&bin,sizeof(bin));syncDirty=true; }
// Only the upload bookkeeping changed: nothing new to send.
void saveVisitFlags() { saveHistory(); }
void recordBag(uint32_t when,bool clockRecovered=false){
  if(when && bin.since && when>=bin.since && when-bin.since<120)return;
  bin.since=when;bin.reserved=when?0:BAG_WAIT_CLOCK;
  if(!clockRecovered)bin.visits=0;
  if(when){
    bags.push(when);
    prefs.putBytes("bags",&bags,sizeof(bags));
  }
  prefs.putBytes("bin",&bin,sizeof(bin));syncDirty=true;
  logLine("Cambio sacchetto registrato");
}
void loadStore() {
  prefs.begin("litter",false);
  if(prefs.getBytesLength("bags")==sizeof(bags))prefs.getBytes("bags",&bags,sizeof(bags));
  if(bags.count>32)bags.count=0;
  auto part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_SPIFFS,"spiffs");
  if(!part || part->encrypted || part->size!=Archive::SECTOR*Archive::PAGES || !archive.begin({part}))
    logLine("Archivio flash non disponibile: partizione assente o gia in uso");
  if(archive.ready){
    archiveCursor=prefs.getUInt("arcCursor",0);
    if(archiveCursor>archive.end() || archivePending()>archive.count)archiveCursor=archive.end()-archive.count;
  }else archiveCursor=archive.end();
  Litter::defaults(cats);memset(&history,0,sizeof(history));
  if(prefs.getBytesLength("cats")==sizeof(cats))prefs.getBytes("cats",&cats,sizeof(cats));
  size_t historyBytes=prefs.getBytesLength("visits");
  if(historyBytes==sizeof(history) || historyBytes==Litter::LEGACY_HISTORY_BYTES){
    if(prefs.getBytes("visits",&history,historyBytes)!=historyBytes || !Litter::restoreStoredHistory(history,historyBytes)){
      memset(&history,0,sizeof(history));logLine("Storico locale non valido");
    }
  }
  if(prefs.getBytesLength("bin")==sizeof(bin))prefs.getBytes("bin",&bin,sizeof(bin));
  memset(&weights,0,sizeof(weights));
  if(prefs.getBytesLength("weights")==sizeof(weights))prefs.getBytes("weights",&weights,sizeof(weights));
  Litter::sanitize(cats);Litter::sanitize(history);Litter::sanitize(weights);
  Litter::retainStoredCats(cats,history);
  tracker.restore(prefs.isKey("count"),prefs.getUInt("count",0));
  if(prefs.getBytesLength("deleted")==sizeof(deleted))prefs.getBytes("deleted",&deleted,sizeof(deleted));
  if(deleted.count>16)deleted.count=0;
  litterAt=prefs.getUInt("litterAt",0);
  wifiSsid=prefs.getString("ssid",Config::WIFI_SSID);wifiPassword=prefs.getString("wpass",Config::WIFI_PASSWORD);
  syncOn=prefs.getBool("syncOn",false);syncUrl=prefs.getString("syncUrl","");syncKey=prefs.getString("syncKey","");
  syncOkAt=prefs.getUInt("syncOkAt",0);
  if(historyBytes==Litter::LEGACY_HISTORY_BYTES)saveHistory(); // atomically replace the old NVS blob
}
// A recognised weight feeds the trend chart and moves the cat's reference weight.
void learnWeight(int8_t cat,uint16_t grams,uint32_t epoch) {
  if(cat<0 || cat>=cats.catCount || !grams)return;
  uint16_t next=Litter::learn(cats.cats[cat].weightG,grams);
  if(Litter::learnAllowed(cats,cat,next)){cats.cats[cat].weightG=next;saveCats();}
  // The chart's days are local days: the log keys them by local midnight.
  if(epoch){Litter::addWeight(weights,cat,uint32_t(localDay(epoch))*86400u,grams);prefs.putBytes("weights",&weights,sizeof(weights));}
}
// The recovery network always uses the password from config.h, never one typed later by mistake.
const char* wifiPasswordForAp() { return Config::WIFI_PASSWORD; }
uint16_t recordVisit(uint16_t weightG,uint16_t durationS,bool counted) {
  Litter::Visit v{};v.epoch=epochNow();v.weightG=weightG;v.durationS=durationS;
  v.cat=Litter::matchCat(cats,weightG);if(counted)v.flags|=Litter::VISIT_COUNTED;
  if(history.count==Litter::MAX_VISITS && archive.ready){
    const auto& oldest=history.v[0];
    bool caughtUp=!archivePending();
    if(!archive.append(oldest,cats))logLine("Errore di scrittura archivio visite");
    else if((caughtUp && (oldest.flags&Litter::VISIT_SYNCED)) || archivePending()>archive.count){
      archiveCursor=caughtUp?archive.end():archive.end()-archive.count;
      prefs.putUInt("arcCursor",archiveCursor);
    }
  }
  uint16_t id=Litter::add(history,v).id;bin.visits++;learnWeight(v.cat,weightG,v.epoch);
  logLine("Visita registrata: "+String(weightG)+" g, "+String(durationS)+" s, "+(v.cat<0?String("gatto non riconosciuto"):String(cats.cats[v.cat].name)));
  return id;
}
// Community mapping, not verified on this unit: DP7 visits (per day, resets), DP8 duration (s),
// DP6 cat weight: grams on some Tonepie models (600-10000), kg x10 on others (6-300);
// DP134 weight in lb x10 (used only if DP6 never shows up).
void trackerSignal(uint8_t id,uint32_t value,uint32_t now) {
  if(!trackerStarted){if(earlyCount<24)early[earlyCount++]={id,value,now};return;}
  if(id==0)tracker.onQuerySent(now);
  else if(id==7)tracker.onCount(value,now);
  else if(id==8 && value && value<=65535)tracker.onDuration(uint16_t(value),now);
  else if(id==6 && value>=5 && value<=300){kgSeen=true;tracker.onWeight(uint16_t(value*100),now);}
  else if(id==6 && value>=500 && value<=30000){kgSeen=true;tracker.onWeight(uint16_t(value),now);}
  else if(id==134 && !kgSeen && value>=10 && value<=660)tracker.onWeight(uint16_t(value*4536/100),now);
}
// Runs once, when the clock is known (or after 30 s without it).
void startTracker(uint32_t now) {
  trackerStarted=true;
  if(clockSynced()){
    // The MCU resets its counter at midnight: a counter saved on another day counts from 0.
    uint16_t today=localDay(epochNow()),saved=prefs.getUShort("countDay",0);
    if(prefs.isKey("count") && saved && saved!=today){tracker.restore(true,0);logLine("Contatore visite di un altro giorno: riparte da 0");}
    // The last visit before the restart, so its late signals patch it instead of making a duplicate.
    if(history.count){
      const auto& v=history.v[history.count-1];uint32_t t=epochNow();
      if(v.epoch && t>=v.epoch && t-v.epoch<Litter::Tracker::LATE_MS/1000){
        tracker.restoreLast(now,(t-v.epoch)*1000,v.flags&Litter::VISIT_COUNTED,v.weightG>0,v.durationS>0);trackerVisitId=v.id;
      }
    }
  }
  for(uint8_t i=0;i<earlyCount;i++)trackerSignal(early[i].id,early[i].value,early[i].at);
  earlyCount=0;
}
void serviceTracker(uint32_t now) {
  if(!clockSynced() && now<30000)return; // let NTP answer first, so visits found at boot get a time
  if(!trackerStarted)startTracker(now);
  Litter::Event e;bool changed=false;
  while(tracker.poll(now,e)){
    changed=true;
    if(e.kind==Litter::Event::New){
      bool counted=tracker.lastCounted();
      for(uint16_t i=1;i<e.n && i<=10;i++)recordVisit(0,0,counted); // missed while offline: nothing known about them
      trackerVisitId=recordVisit(e.weightG,e.durationS,counted);
      continue;
    }
    // Patches belong to the tracker's last visit: gone if it was deleted meanwhile.
    Litter::Visit* v=Litter::find(history,trackerVisitId);
    if(!v)continue;
    Litter::touch(*v);
    if(e.kind==Litter::Event::PatchCount)v->flags|=Litter::VISIT_COUNTED;
    else if(e.kind==Litter::Event::PatchDuration)v->durationS=e.durationS;
    else{
      bool learned=v->weightG>0; // a repeated weight updates the visit but is not learned twice
      v->weightG=e.weightG;
      if(!(v->flags&Litter::VISIT_MANUAL)){v->cat=Litter::matchCat(cats,e.weightG);if(!learned)learnWeight(v->cat,e.weightG,v->epoch);}
    }
  }
  if(changed)saveVisits();
  // Only the part of the counter already turned into saved visits: a restart before a visit is saved finds it again.
  if(tracker.countDirty){tracker.countDirty=false;prefs.putUInt("count",tracker.committed());if(clockSynced())prefs.putUShort("countDay",localDay(epochNow()));}
}
void sendBoolDP(uint8_t id,bool value) {
  uint8_t p[]={id,1,0,1,uint8_t(value)};sendFrame(0x06,p,sizeof(p));
}
void sendValueDP(uint8_t id,uint32_t value) {
  uint8_t p[]={id,2,0,4,uint8_t(value>>24),uint8_t(value>>16),uint8_t(value>>8),uint8_t(value)};
  sendFrame(0x06,p,sizeof(p));
}
Datapoint* findDp(uint8_t id) {
  for(auto& d:dps)if(d.used && d.id==id)return &d;
  return nullptr;
}
const char* labelEn(uint8_t id) {
  switch(id){
    case 22:return "Fault (bits to verify)";case 24:return "State (index to verify)";
    case 101:return "Manual clean";case 102:return "Empty";
    case 104:return "Presence (to verify)";case 105:return "Auto clean";
    case 114:return "Child lock (to verify)";case 126:return "Level litter (to verify)";case 127:return "Bag change (to verify)";case 129:return "Deodorise after clean (to verify)";
    case 117:return "Wait before cleaning (min)";case 118:return "Cleaning interval (min)";
    default:return "To verify / read only";
  }
}
const char* label(uint8_t id) {
  if(english())return labelEn(id);
  switch(id){
    case 22:return "Fault (bit da verificare)";case 24:return "Stato (indice da verificare)";
    case 101:return "Pulizia manuale";case 102:return "Svuotamento";
    case 104:return "Presenza (da verificare)";case 105:return "Auto-clean";
    case 114:return "Blocco bambini (da verificare)";case 126:return "Livella lettiera (da verificare)";case 127:return "Cambio sacchetto (da verificare)";case 129:return "Deodorante dopo pulizia (da verificare)";
    case 117:return "Attesa pulizia (min)";case 118:return "Intervallo pulizia (min)";
    default:return "Da verificare / sola lettura";
  }
}
const char* typeName(uint8_t type) {
  const char* names[]={"RAW","BOOL","VALUE","STRING","ENUM","BITMAP"};
  return type<6?names[type]:"?";
}
uint32_t number(const Datapoint& d) {
  uint32_t n=0;for(size_t i=0;i<d.len && i<4;++i)n=(n<<8)|d.data[i];return n;
}
String display(const Datapoint& d) {
  if(d.type==1)return d.data[0]?"true":"false";
  if(d.type==2)return String(int32_t(Tuya::read32(d.data)));
  if(d.type==4 || d.type==5)return String(number(d));
  // Strings are escaped by JSON and inserted as textContent in the browser.
  if(d.type==3){String s;for(size_t i=0;i<d.len && i<128;i++)s+=d.data[i]>=32&&d.data[i]<127?char(d.data[i]):'.';if(d.len>128)s+=" [truncated]";return s;}
  return hex(d.data,min(size_t(d.len),size_t(128)))+(d.len>128?" [truncated]":"");
}
void invalidate() {
  for(auto& d:dps)d.used=false;
  armed=false;networkAck=false;networkReported=255;queryScheduled=false;
  if(pending.active){pending.active=false;commandIt="MCU scollegata/riavviata: esito sconosciuto, non ripetere automaticamente";commandEn="MCU disconnected/restarted: result unknown, do not repeat automatically";}
}
void reportDps(const uint8_t* p,size_t n) {
  if(!Tuya::validDps(p,n)){++badDp;logLine("Report DP malformato: intero report ignorato");return;}
  for(size_t pos=0;pos<n;){
    uint8_t id=p[pos],type=p[pos+1];size_t len=(size_t(p[pos+2])<<8)|p[pos+3];
    Datapoint* d=findDp(id);
    if(!d)for(auto& candidate:dps)if(!candidate.used){d=&candidate;break;}
    // A boot snapshot is not a button press. Ignore echoes of a web reset.
    if(d && id==127 && type==1 && online() &&
       Litter::bagPressed(d->used && d->type==1,d->data[0],p[pos+4]==1))
      recordBag(epochNow());
    if(d){d->used=true;d->id=id;d->type=type;d->len=len;d->seen=millis();memcpy(d->data,p+pos+4,min(len,sizeof(d->data)));
      if(pending.active && pending.id==id && pending.type==type && number(*d)==pending.value){
        pending.active=false;commandIt="DP "+String(id)+" riportato con valore richiesto; azione fisica non verificata";commandEn="DP "+String(id)+" reported with the requested value; physical action not verified";logLine(commandIt);
      }
      if(type==2 && (id==6||id==7||id==8||id==134))trackerSignal(id,Tuya::read32(d->data),millis());
    }else logLine("Cache DP piena: report non memorizzato");
    pos+=4+len;
  }
}
void onFrame(uint8_t version,uint8_t cmd,const uint8_t* p,size_t n) {
  char prefix[45];snprintf(prefix,sizeof(prefix),"RX v%02X cmd%02X len%u ",version,cmd,unsigned(n));logLine(String(prefix)+hex(p,n));
  // Standard MCU reports version 3. Reject module echoes and unknown dialects.
  if(version!=3){logLine("Versione MCU inattesa: ignorata (attesa 03)");return;}
  switch(cmd){
    case 0x00:
      if(n!=1 || p[0]>1)return;
      if(p[0]==0 || !online() || initState==Init::Heartbeat){
        invalidate();initState=Init::Product;lastInitTx=millis();sendFrame(0x01);
      }
      heard=true;lastHeartbeat=millis();break;
    case 0x01:
      if(initState==Init::Product && n){initState=Init::Mode;lastInitTx=millis();sendFrame(0x02);}break;
    case 0x02:
      if(initState==Init::Mode && (n==0 || n==2)){
        initState=Init::Ready;networkAck=false;
        if(n==2)logLine("Modo autonomo MCU: pin LED/reset ricevuti ma NON pilotati");
        // Network status is sent by loop(), then query follows it.
      }break;
    case 0x03:if(n==0){networkAck=true;netTries=0;queryScheduled=true;queryDue=millis()+100;}break;
    case 0x04:case 0x05:
      // Acknowledge physical pairing requests; credentials stay fixed.
      if((cmd==4 && n==0)||(cmd==5 && n==1)){sendFrame(cmd);armed=false;logLine("Richiesta pairing MCU: credenziali fisse, invii disabilitati");}break;
    case 0x07:reportDps(p,n);break;
    case 0x1c:{
      // Local time request: flag, year-2000, month, day, hour, minute, second, weekday (1 = Monday).
      uint8_t answer[8]{};time_t t=time(nullptr);struct tm local;
      if(clockSynced() && localtime_r(&t,&local)){
        answer[0]=1;answer[1]=uint8_t(local.tm_year-100);answer[2]=uint8_t(local.tm_mon+1);answer[3]=uint8_t(local.tm_mday);
        answer[4]=uint8_t(local.tm_hour);answer[5]=uint8_t(local.tm_min);answer[6]=uint8_t(local.tm_sec);answer[7]=uint8_t(local.tm_wday?local.tm_wday:7);
      }
      sendFrame(cmd,answer,sizeof(answer));break;}
    default:break; // No motor control, firmware update, reset or sensor overrides.
  }
}
Tuya::Parser parser(onFrame);

void reply(int code,const String& it,const String& en){
  StaticJsonDocument<512> doc;doc["message"]=english()?en:it;String body;serializeJson(doc,body);server.send(code,"application/json",body);
}
bool allowedHost(){
  String host=server.hostHeader();host.toLowerCase();
  int colon=host.indexOf(':');if(colon>=0)host=host.substring(0,colon);
  if(apOn && host==WiFi.softAPIP().toString())return true;
  return host==WiFi.localIP().toString() || host=="tonepie.local" || host=="tonepie" || host=="tonepie.fritz.box";
}
bool protect(){
  if(!allowedHost()){reply(403,"Host non ammesso","Host not allowed");return false;}
  if(server.header("X-Tonepie-Token")!=token){reply(403,"Ricarica la dashboard prima di inviare","Reload the page before sending");return false;}
  return true;
}
bool canWrite(uint8_t id,uint8_t type){
  if(!isArmed()){reply(409,"Abilita gli invii dalla dashboard","Enable sending from the dashboard first");return false;}
  if(!online() || initState!=Init::Ready){reply(409,"MCU non pronta","MCU not ready");return false;}
  if(pending.active || (wrote && uint32_t(millis()-lastWrite)<2000)){reply(429,"Attendi l'esito del comando precedente","Wait for the previous command's result");return false;}
  auto d=findDp(id);
  // DP126 (level litter) is a push button this MCU never reports: it cannot be checked against a report.
  if(id==126 && !d)return true;
  if(!d || d->type!=type || uint32_t(millis()-d->seen)>Config::DP_FRESH_MS){reply(409,"DP assente, obsoleto o tipo inatteso: esegui query e verifica la mappatura","DP missing, stale or of unexpected type: run a query and check the mapping");return false;}
  return true;
}
void writeDp(uint8_t id,uint8_t type,uint32_t value){
  if(!canWrite(id,type))return;
  // Best-effort additional vetoes only. Original MCU remains authoritative.
  if((id==101||id==102||id==126||id==127) && value){ // anything that may move the drum
    auto presence=findDp(104);auto fault=findDp(22);auto lock=findDp(114);
    if((presence && presence->type==1 && number(*presence)) ||
       (fault && fault->type==5 && number(*fault)) ||
       (lock && lock->type==1 && number(*lock))){reply(409,"Presenza, fault o blocco segnalato: comando bloccato","Presence, fault or lock reported: command blocked");return;}
  }
  lastWrite=millis();wrote=true;
  if(id==126 && !findDp(126)){ // push button never reported: nothing to wait for
    sendBoolDP(id,value!=0);
    commandIt="DP126 trasmesso: la lettiera non conferma questo comando";commandEn="DP126 sent: the litter box does not confirm this command";
    reply(202,commandIt,commandEn);return;
  }
  pending.active=true;pending.id=id;pending.type=type;pending.value=value;pending.since=millis();
  if(type==1)sendBoolDP(id,value!=0);else sendValueDP(id,value);
  commandIt="DP "+String(id)+" trasmesso: attesa report, esecuzione non confermata";
  commandEn="DP "+String(id)+" sent: waiting for the report, execution not confirmed";
  queryDue=millis()+500;queryScheduled=true;reply(202,commandIt,commandEn);
}
bool parseUnsigned(const String& s,uint32_t& value){
  if(s.isEmpty() || s.length()>10)return false;uint64_t n=0;
  for(size_t i=0;i<s.length();i++){if(s[i]<'0'||s[i]>'9')return false;n=n*10+(s[i]-'0');if(n>UINT32_MAX)return false;}
  value=uint32_t(n);return true;
}
void stateApi(){
  if(!allowedHost()){reply(403,"Host non ammesso","Host not allowed");return;}
  DynamicJsonDocument doc(45000);
  doc["firmware"]=Config::FIRMWARE_VERSION;doc["mcu_rx"]=Config::MCU_RX;doc["mcu_tx"]=Config::MCU_TX;
  doc["token"]=token;doc["ip"]=WiFi.localIP().toString();doc["online"]=online();doc["ready"]=online()&&initState==Init::Ready;
  doc["armed"]=isArmed();doc["pending"]=pending.active;doc["command"]=english()?commandEn:commandIt;
  doc["frames"]=parser.frames;doc["bad_checksum"]=parser.badChecksum;doc["bad_length"]=parser.badLength;
  doc["timeouts"]=parser.timeouts;doc["bad_dp"]=badDp;doc["heap"]=ESP.getFreeHeap();
  doc["ssid"]=wifiSsid;doc["recovery_ap"]=apOn;
  doc["uptime_s"]=millis()/1000;doc["reset_reason"]=int(esp_reset_reason());
  JsonArray array=doc.createNestedArray("dps");
  for(const auto& d:dps)if(d.used){auto j=array.createNestedObject();j["id"]=d.id;j["label"]=label(d.id);j["type"]=typeName(d.type);j["value"]=display(d);j["age_ms"]=uint32_t(millis()-d.seen);}
  JsonArray logArray=doc.createNestedArray("logs");
  for(size_t i=0;i<logCount;i++)logArray.add(logs[(logHead+60-logCount+i)%60]);
  if(doc.overflowed()){reply(503,"Memoria dashboard insufficiente","Not enough memory for the dashboard");return;}
  String body;serializeJson(doc,body);server.sendHeader("Cache-Control","no-store");server.send(200,"application/json",body);
}
String snapshotJson(Litter::SyncWindow window){
  DynamicJsonDocument doc(11000); // ~9 KB with 64 visits and 16 deletions
  doc["device"]=deviceId;doc["firmware"]=Config::FIRMWARE_VERSION;doc["now"]=epochNow();
  JsonArray c=doc.createNestedArray("cats");
  for(int i=0;i<cats.catCount;i++){auto j=c.createNestedObject();j["index"]=i;j["name"]=cats.cats[i].name;j["color"]=cats.cats[i].color;j["weightG"]=cats.cats[i].weightG;}
  JsonObject b=doc.createNestedObject("bin");b["since"]=bagSent?bagSent:bin.since;b["visits"]=bin.visits;b["limit"]=cats.binLimitVisits;
  doc["litterAt"]=litterAt;
  JsonArray v=doc.createNestedArray("visits");
  archiveSent=0;
  // Drain older offline visits after current data. Never mix non-contiguous
  // windows: the server infers deletions from gaps inside a window.
  if(!window.count && archivePending()){
    uint32_t n=min(archivePending(),uint32_t(Litter::SYNC_VISITS));
    for(uint32_t i=0;i<n;i++){
      Archive::Row x;char name[24];
      if(!archive.get(archivePending()-1-i,x,name))return String();
      int cat=-1;
      for(int k=0;k<cats.catCount;k++)if(*name && !strcmp(name,cats.cats[k].name))cat=k;
      auto j=v.createNestedObject();j["id"]=x.id;j["t"]=x.epoch;j["g"]=x.grams;
      j["s"]=x.seconds;j["cat"]=cat;j["manual"]=(x.flags&Litter::VISIT_MANUAL)!=0;
    }
    archiveSent=archiveCursor+n;
  }
  for(int i=window.first;i<window.first+window.count;i++){const auto& x=history.v[i];auto j=v.createNestedObject();
    j["id"]=x.id;j["t"]=x.epoch;j["g"]=x.weightG;j["s"]=x.durationS;j["cat"]=x.cat;j["manual"]=(x.flags&Litter::VISIT_MANUAL)!=0;}
  JsonArray d=doc.createNestedArray("deleted");
  for(int i=0;i<deletedSent;i++){auto j=d.createNestedObject();j["id"]=deleted.refs[i].id;j["t"]=deleted.refs[i].epoch;}
  if(doc.overflowed())return String();
  String out;serializeJson(doc,out);return out;
}
void syncWorker(void*){
  for(;;){
    ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    uint32_t started=millis();int code=0,firstError=0;uint8_t attempts=0;
    // Snapshots are idempotent. A transient TCP failure must not send an explicit
    // "Send now" request straight into the minutes-long back-off.
    for(uint8_t attempt=0;attempt<3;attempt++){
      if(attempt)vTaskDelay(pdMS_TO_TICKS(attempt*1000));
      attempts++;
      WiFiClient plain;WiFiClientSecure secure;HTTPClient http;
      bool tls=syncTarget.startsWith("https://");
      if(tls){secure.setInsecure();secure.setHandshakeTimeout(4);} // home servers usually have self-signed certificates
      http.setReuse(false);http.setConnectTimeout(4000);http.setTimeout(6000);
      if(tls?http.begin(secure,syncTarget):http.begin(plain,syncTarget)){
        http.addHeader("Content-Type","application/json");http.addHeader("Authorization",syncAuth);
        code=http.POST(syncBody);http.end();
      }else code=HTTPC_ERROR_CONNECTION_REFUSED;
      if(code>=0)break; // HTTP replies (including a wrong key or invalid data) are final.
      if(!firstError)firstError=code;
    }
    syncBody=String();syncCode=code;syncWorkerAttempts=attempts;
    syncWorkerDurationMs=uint32_t(millis()-started);syncWorkerFirstError=firstError;syncDone=true;syncBusy=false;
  }
}
String syncErrorText(int code,bool en){
  switch(code){
    case -100:return en?"local archive read failed":"lettura archivio locale fallita";
    case 0:return "";
    // HTTPClient uses -1 for every failed TCP connect, including a timeout.
    case HTTPC_ERROR_CONNECTION_REFUSED:return en?"cannot connect to the server":"impossibile connettersi al server";
    case HTTPC_ERROR_READ_TIMEOUT:return en?"no answer in time":"nessuna risposta in tempo";
    case HTTPC_ERROR_CONNECTION_LOST:case HTTPC_ERROR_NOT_CONNECTED:return en?"connection lost":"connessione persa";
    case 401:return en?"wrong API key":"chiave API errata";
    case 400:return en?"data refused by the server":"dati rifiutati dal server";
  }
  if(code<0)return String(en?"network error ":"errore di rete ")+code;
  return String("HTTP ")+code;
}
void serviceSync(uint32_t now){
  if(!syncTask || syncBusy)return;
  if(syncDone){
    syncDone=false;int code=syncCode;
    syncResultId=syncRequestId;syncAttempts=syncWorkerAttempts;syncDurationMs=syncWorkerDurationMs;
    syncResultCode=code;syncFirstError=syncWorkerFirstError;
    if(syncTaskGen!=syncGen){syncDirty=true;} // settings changed meanwhile: that answer came from the old server
    else if(code>=200 && code<300){
      if(syncFails)logLine("Server storico: invio ripreso, HTTP "+String(code));
      syncOkAt=epochNow();syncFails=0;syncErrCode=0;prefs.putUInt("syncOkAt",syncOkAt);
      // Visits unchanged since the snapshot was built are now on the server.
      Litter::finishSending(history,true);
      if(Litter::hasUnsent(history))syncDirty=true;
      if(archiveSent){
        if(archiveSent>archiveCursor){archiveCursor=archiveSent;prefs.putUInt("arcCursor",archiveCursor);}
      }else saveVisitFlags();
      if(archive.ready && archivePending())syncDirty=true;
      if(bagSent && bags.acknowledge(bagSent)){
        prefs.putBytes("bags",&bags,sizeof(bags));
        if(bags.count || bin.since!=bagSent)syncDirty=true;
      }
      // Deletions reported in this snapshot are now on the server; newer ones stay queued.
      if(deletedSent){memmove(deleted.refs,deleted.refs+deletedSent,(deleted.count-deletedSent)*sizeof(DeletedRef));deleted.count-=deletedSent;saveDeleted();}
    }else{
      syncDirty=true;syncFails++;syncErrCode=code;
      syncFailureAt=epochNow();syncFailureCode=code;
      logLine("Server storico: invio fallito, codice "+String(code)+", "+String(syncAttempts)+" tentativi in "+String(syncDurationMs)+" ms");
    }
    deletedSent=0;
    Litter::finishSending(history,false); // failed or settings changed: leave them queued
  }
  if(!syncOn || syncUrl.isEmpty() || syncKey.isEmpty() || WiFi.status()!=WL_CONNECTED || !clockSynced())return;
  if(uint32_t(now-wifiUpAt)<10000)return; // right after connecting the first request often fails
  // Changes go out within seconds; otherwise a heartbeat every 15 min. Failures: 30 s, doubling up to 5 min.
  uint32_t wait=syncFails?min(300000u,15000u<<min(syncFails,uint32_t(5))):(syncDirty?3000u:900000u);
  if(syncLastTry && uint32_t(now-syncLastTry)<wait)return;
  syncLastTry=now;if(!syncLastTry)syncLastTry=1;syncDirty=false;syncTryAt=epochNow();syncRequestId++;
  auto window=Litter::syncWindow(history);
  bool replay=archive.ready && archivePending() && !deleted.count && !Litter::hasUnsent(history);
  if(replay)window={0,0};
  Litter::markSending(history,window);
  // Deletions travel only with the newest window. Otherwise their ids could
  // widen the server's inferred deletion window across visits in later batches.
  deletedSent=window.first+window.count==history.count?deleted.count:0;
  bagSent=bags.count?bags.times[0]:0;
  syncBody=snapshotJson(window);syncTaskGen=syncGen;
  if(syncBody.isEmpty()){
    Litter::finishSending(history,false);syncDirty=true;syncFails++;syncErrCode=-100;
    syncResultId=syncRequestId;syncResultCode=syncErrCode;return;
  }
  syncTarget=syncUrl+"/api/ingest";syncAuth="Bearer "+syncKey;
  syncBusy=true;xTaskNotifyGive(syncTask);
}
// History for the home page, fetched from the server by the ESP: the page never talks to the server itself,
// so browsers that block requests from one local address to another (and ad blockers) do not matter.
class ClientOut : public Stream { // streams the server's answer to the browser without buffering it
public:
  uint32_t until=0; // deadline: returning 0 makes HTTPClient stop reading
  size_t write(uint8_t c) override { return write(&c,1); }
  size_t write(const uint8_t* b,size_t n) override {
    if(!server.client().connected() || int32_t(millis()-until)>=0)return 0;
    server.sendContent((const char*)b,n);return n;
  }
  int available() override { return 0; } int read() override { return -1; } int peek() override { return -1; } void flush() override {}
};
void historyApi(){
  if(!allowedHost()){reply(403,"Host non ammesso","Host not allowed");return;}
  if(!syncOn || syncUrl.isEmpty()){reply(404,"Server storico non configurato","History server not configured");return;}
  uint32_t days=90;parseUnsigned(server.arg("days"),days);if(days>3660)days=3660;
  // This runs on the loop task: short timeouts and a total deadline keep the MCU link alive (its timeout is 15 s).
  WiFiClient plain;WiFiClientSecure secure;HTTPClient http;
  bool tls=syncUrl.startsWith("https://");if(tls){secure.setInsecure();secure.setHandshakeTimeout(4);}
  http.setConnectTimeout(2500);http.setTimeout(3000);
  String url=syncUrl+"/api/history?device="+deviceId+"&days="+String(days);
  if(!(tls?http.begin(secure,url):http.begin(plain,url))){reply(502,"Server storico non raggiungibile","History server unreachable");return;}
  http.addHeader("Authorization","Bearer "+syncKey);
  int code=http.GET();
  if(code==404){http.end();reply(404,"Nessun dato sul server per questa lettiera","No data on the server for this litter box yet");return;}
  if(code!=200){http.end();reply(502,"Server storico non raggiungibile: "+syncErrorText(code,false),"History server unreachable: "+syncErrorText(code,true));return;}
  // The server answers again: uploads waiting in a long back-off go out now instead of minutes later.
  if(syncFails){syncFails=0;syncLastTry=0;syncDirty=true;}
  server.sendHeader("Cache-Control","no-store");server.setContentLength(CONTENT_LENGTH_UNKNOWN);server.send(200,"application/json","");
  ClientOut out;out.until=millis()+8000;http.writeToStream(&out);http.end();server.sendContent("");
}
// Settings of the history server from the home page. An empty key keeps the one already saved, but only
// for the same address: otherwise anyone on the network could point the ESP at their own server and get the key.
void syncApi(){
  if(!protect())return;
  bool on=server.arg("enabled")=="1";String url=server.arg("url"),key=server.arg("key");url.trim();key.trim();
  while(url.endsWith("/"))url.remove(url.length()-1);
  if(url.length()>120 || url.indexOf(' ')>=0 || (!url.isEmpty() && !url.startsWith("http://") && !url.startsWith("https://"))){
    reply(400,"Indirizzo non valido: deve iniziare con http:// o https://","Invalid address: it must start with http:// or https://");return;}
  if(!key.isEmpty() && (key.length()<16 || key.length()>64)){reply(400,"La chiave deve avere da 16 a 64 caratteri","The key must be 16 to 64 characters");return;}
  if(key.isEmpty() && url==syncUrl)key=syncKey;
  if(on && key.isEmpty() && !url.isEmpty() && url!=syncUrl){reply(400,"Nuovo indirizzo: inserisci di nuovo la chiave","New address: enter the key again");return;}
  if(on && (url.isEmpty() || key.isEmpty())){reply(400,"Per attivarlo servono indirizzo e chiave","Address and key are needed to enable it");return;}
  if(url!=syncUrl && archive.ready && !url.isEmpty()){
    archiveCursor=archive.end()-archive.count;prefs.putUInt("arcCursor",archiveCursor);
  }
  syncOn=on;syncUrl=url;syncKey=key;prefs.putBool("syncOn",on);prefs.putString("syncUrl",url);prefs.putString("syncKey",key);
  syncDirty=true;syncFails=0;syncLastTry=0;syncErrCode=0;syncOkAt=0;prefs.putUInt("syncOkAt",0);syncGen++;
  for(int i=0;i<history.count;i++)Litter::touch(history.v[i]); // another server has none of them
  logLine(String("Server storico ")+(on?"attivo: "+url:"disattivato"));
  reply(200,"Impostazioni del server salvate","Server settings saved");
}
void archiveApi(){
  if(!allowedHost()){reply(403,"Host non ammesso","Host not allowed");return;}
  if(!archive.ready){reply(503,"Archivio non disponibile","Archive unavailable");return;}
  uint32_t offset=0;
  if(!parseUnsigned(server.arg("offset"),offset)){reply(400,"Indice non valido","Invalid offset");return;}
  DynamicJsonDocument doc(10000);
  doc["total"]=archive.count;
  auto rows=doc.createNestedArray("visits");
  for(unsigned i=0;i<50 && offset<archive.count;i++,offset++){
    Archive::Row r;char name[24];
    if(!archive.get(offset,r,name)){reply(500,"Errore archivio","Archive read error");return;}
    auto j=rows.createNestedObject();j["name"]=String(name);j["t"]=r.epoch;j["g"]=r.grams;j["s"]=r.seconds;
  }
  if(doc.overflowed()){reply(503,"Memoria insufficiente","Not enough memory");return;}
  String body;serializeJson(doc,body);server.sendHeader("Cache-Control","no-store");server.send(200,"application/json",body);
}
void homeApi(){
  if(!allowedHost()){reply(403,"Host non ammesso","Host not allowed");return;}
  DynamicJsonDocument doc(26000); // metadata and weights; visits are streamed below
  doc["firmware"]=Config::FIRMWARE_VERSION;doc["token"]=token;doc["now"]=epochNow();
  doc["archive_capacity"]=archive.ready?Archive::PAGES*Archive::ROWS:0;
  doc["archive_pending"]=archivePending();
  doc["archive_count"]=archive.ready?archive.count:0;doc["bag_pending"]=bags.count;
  doc["history_capacity"]=Litter::MAX_VISITS;doc["history_stored"]=historyStored;
  doc["history_bytes"]=prefs.getBytesLength("visits");doc["history_free_entries"]=prefs.freeEntries();
  JsonObject m=doc.createNestedObject("mcu");
  m["online"]=online();m["ready"]=online()&&initState==Init::Ready;m["pending"]=pending.active;m["armed"]=isArmed();
  auto presence=findDp(104);auto fault=findDp(22);auto lock=findDp(114);
  if(presence && presence->type==1)m["presence"]=number(*presence)!=0;
  if(fault && fault->type==5)m["fault"]=number(*fault);
  if(lock && lock->type==1)m["lock"]=number(*lock)!=0;
  // Settings kept by the MCU, editable from the home: absent until the MCU reports them.
  auto autoClean=findDp(105);auto wait=findDp(117);auto odor=findDp(129);
  if(autoClean && autoClean->type==1)m["auto"]=number(*autoClean)!=0;
  if(wait && wait->type==2)m["wait_min"]=number(*wait);
  if(odor && odor->type==1)m["odor"]=number(*odor)!=0;
  JsonObject c=doc.createNestedObject("config");
  c["tolerance_g"]=cats.toleranceG;c["bin_limit_visits"]=cats.binLimitVisits;
  JsonArray catArray=c.createNestedArray("cats");
  for(int i=0;i<cats.catCount;i++){auto j=catArray.createNestedObject();j["name"]=cats.cats[i].name;j["weight_g"]=cats.cats[i].weightG;j["color"]=cats.cats[i].color;
    JsonArray days=j.createNestedArray("days");JsonArray grams=j.createNestedArray("grams"); // daily averages, oldest first
    for(int k=0;k<weights.count[i];k++){days.add(weights.p[i][k].day);grams.add(weights.p[i][k].grams);}}
  doc["litter_at"]=litterAt;
  JsonObject sync=doc.createNestedObject("sync");
  sync["enabled"]=syncOn;sync["url"]=syncUrl;sync["device"]=deviceId;sync["key_set"]=!syncKey.isEmpty();
  sync["ok_at"]=syncOkAt;sync["error"]=syncErrorText(syncErrCode,english());sync["pending"]=syncOn&&(syncDirty||syncBusy);
  sync["busy"]=bool(syncBusy);sync["try_at"]=syncTryAt;sync["deleted"]=deleted.count;sync["dirty"]=bool(syncDirty);
  sync["request_id"]=syncRequestId;sync["result_id"]=syncResultId;sync["code"]=syncResultCode;sync["first_error"]=syncFirstError;
  sync["attempts"]=syncAttempts;sync["duration_ms"]=syncDurationMs;
  sync["failure_at"]=syncFailureAt;sync["failure_code"]=syncFailureCode;
  uint32_t backoff=syncFails?min(300000u,15000u<<min(syncFails,uint32_t(5))):(syncDirty?3000u:900000u);
  sync["next_s"]=syncOn&&syncLastTry?(uint32_t(millis()-syncLastTry)>=backoff?0:(backoff-uint32_t(millis()-syncLastTry))/1000):0;
  JsonObject b=doc.createNestedObject("bin");b["since"]=bin.since;b["visits"]=bin.visits;
  if(doc.overflowed()){reply(503,"Memoria insufficiente","Not enough memory");return;}
  String body;serializeJson(doc,body);doc.clear();doc.shrinkToFit();
  body.remove(body.length()-1);body+=",\"visits\":[";
  server.sendHeader("Cache-Control","no-store");server.setContentLength(CONTENT_LENGTH_UNKNOWN);server.send(200,"application/json",body);
  body=String();String chunk;chunk.reserve(1150);
  for(int i=int(history.count)-1;i>=0;i--){const auto& v=history.v[i];char row[160];
    snprintf(row,sizeof(row),"%s{\"id\":%u,\"t\":%lu,\"g\":%u,\"s\":%u,\"cat\":%d,\"manual\":%s,\"sent\":%s}",
      i==int(history.count)-1?"":",",v.id,(unsigned long)v.epoch,v.weightG,v.durationS,int(v.cat),
      v.flags&Litter::VISIT_MANUAL?"true":"false",v.flags&Litter::VISIT_SYNCED?"true":"false");
    chunk+=row;if(chunk.length()>=1000){server.sendContent(chunk);chunk="";}
  }
  chunk+="]}";server.sendContent(chunk);server.sendContent("");
}
// Truncates on a UTF-8 character boundary.
void copyName(char* out,size_t cap,const char* in){
  size_t n=strlen(in);
  if(n>=cap){n=cap-1;while(n && (uint8_t(in[n])&0xC0)==0x80)--n;}
  memcpy(out,in,n);out[n]=0;
}
void configApi(){
  if(!protect())return;
  StaticJsonDocument<1536> doc;
  if(deserializeJson(doc,server.arg("plain"))){reply(400,"Dati non validi","Invalid data");return;}
  JsonArray list=doc["cats"].as<JsonArray>();
  if(list.isNull() || list.size()>size_t(Litter::MAX_CATS)){reply(400,"Massimo 4 gatti","At most 4 cats");return;}
  Litter::Settings next;Litter::defaults(next);
  int8_t from[Litter::MAX_CATS];bool taken[Litter::MAX_CATS]{};
  for(JsonObject c:list){
    String name=c["name"]|"";name.trim();uint32_t weight=c["weight_g"]|0u;
    if(name.isEmpty() || weight<500 || weight>20000){reply(400,"Ogni gatto richiede un nome e un peso fra 0,5 e 20 kg","Each cat needs a name and a weight between 0.5 and 20 kg");return;}
    // "from": index this cat had before the edit, so its visits and weight history follow it.
    int previous=c["from"]|-1;
    if(previous<0 || previous>=cats.catCount || taken[previous])previous=-1;else taken[previous]=true;
    from[next.catCount]=int8_t(previous);
    Litter::Cat& cat=next.cats[next.catCount++];
    copyName(cat.name,sizeof(cat.name),name.c_str());cat.weightG=uint16_t(weight);cat.color=uint8_t((c["color"]|0u)%6);
  }
  next.toleranceG=Litter::clampU16(doc["tolerance_g"]|uint32_t(cats.toleranceG),100,3000);
  next.binLimitVisits=Litter::clampU16(doc["bin_limit_visits"]|uint32_t(cats.binLimitVisits),5,500);
  for(int i=0;i<next.catCount;i++)for(int j=i+1;j<next.catCount;j++){
    uint16_t a=next.cats[i].weightG,b=next.cats[j].weightG;
    if((a>b?a-b:b-a)<Litter::MIN_GAP_G){reply(400,"Due gatti hanno quasi lo stesso peso: non potrei distinguerli","Two cats have almost the same weight: they could not be told apart");return;}
  }
  Litter::remapCats(history,weights,weightScratch,from,next.catCount);
  for(int i=0;i<history.count;i++)Litter::touch(history.v[i]); // names or numbering may have changed
  cats=next;Litter::rematch(cats,history);saveCats();saveVisits();prefs.putBytes("weights",&weights,sizeof(weights));
  reply(200,"Impostazioni salvate","Settings saved");
}
void visitApi(){
  if(!protect())return;
  uint32_t id;
  Litter::Visit* v=parseUnsigned(server.arg("id"),id)&&id<=65535?Litter::find(history,uint16_t(id)):nullptr;
  if(!v){reply(404,"Visita non trovata","Visit not found");return;}
  String cat=server.arg("cat");uint32_t index;
  if(cat=="delete"){
    if(deleted.count==16){memmove(deleted.refs,deleted.refs+1,15*sizeof(DeletedRef));deleted.count--;if(deletedSent)deletedSent--;}
    deleted.refs[deleted.count++]={v->id,v->epoch};saveDeleted();
    // Only visits after the last bag change are part of the current count.
    if(!(v->epoch && bin.since && v->epoch<bin.since) && bin.visits)bin.visits--;
    Litter::remove(history,uint16_t(id));saveVisits();reply(200,"Visita eliminata","Visit deleted");return;
  }
  if(cat=="-1")v->cat=Litter::CAT_UNKNOWN;
  else if(parseUnsigned(cat,index) && index<cats.catCount){
    bool changed=v->cat!=int8_t(index);v->cat=int8_t(index);
    // A correction teaches the new weight, unless it is too far off to be a plausible reading of that cat.
    uint16_t reference=cats.cats[index].weightG;
    uint32_t distance=v->weightG>reference?v->weightG-reference:reference-v->weightG;
    if(changed && distance<=2u*cats.toleranceG)learnWeight(v->cat,v->weightG,v->epoch);
  }else{reply(400,"Gatto non valido","Invalid cat");return;}
  Litter::touch(*v);v->flags|=Litter::VISIT_MANUAL;saveVisits();reply(200,"Visita aggiornata","Visit updated");
}
void page(const char* html){
  if(!allowedHost()){reply(403,"Host non ammesso","Host not allowed");return;}
  server.sendHeader("X-Frame-Options","DENY");server.sendHeader("Cache-Control","no-store");server.send_P(200,"text/html; charset=utf-8",html);
}
// Icons for "Add to Home Screen": no host check, they reveal nothing.
void icon(const uint8_t* png,size_t size){
  server.sendHeader("Cache-Control","max-age=604800");server.send_P(200,"image/png",(const char*)png,size);
}
const char MANIFEST[] PROGMEM = R"J({"name":"Tonepie","short_name":"Tonepie","start_url":"/","scope":"/","display":"standalone",
"background_color":"#f4efe8","theme_color":"#f4efe8","icons":[{"src":"/icon-192.png","sizes":"192x192","type":"image/png","purpose":"any maskable"},
{"src":"/icon-512.png","sizes":"512x512","type":"image/png","purpose":"any maskable"}]})J";
void setupWeb(){
  const char* headers[]={"X-Tonepie-Token","X-Tonepie-Ota","X-Tonepie-Lang"};server.collectHeaders(headers,3);
  server.on("/",HTTP_GET,[]{page(HOME_UI);});
  server.on("/dev",HTTP_GET,[]{page(WEB_UI);}); // MCU developer page: not linked from the home
  server.on("/apple-touch-icon.png",HTTP_GET,[]{icon(ICON_180,sizeof(ICON_180));});
  server.on("/apple-touch-icon-precomposed.png",HTTP_GET,[]{icon(ICON_180,sizeof(ICON_180));});
  server.on("/icon-192.png",HTTP_GET,[]{icon(ICON_192,sizeof(ICON_192));});
  server.on("/icon-512.png",HTTP_GET,[]{icon(ICON_512,sizeof(ICON_512));});
  server.on("/manifest.webmanifest",HTTP_GET,[]{server.sendHeader("Cache-Control","max-age=86400");server.send_P(200,"application/manifest+json",MANIFEST);});
  server.on("/api/state",HTTP_GET,stateApi);
  server.on("/api/archive",HTTP_GET,archiveApi);
  server.on("/api/home",HTTP_GET,homeApi);
  server.on("/api/config",HTTP_POST,configApi);
  server.on("/api/visit",HTTP_POST,visitApi);
  server.on("/api/sync",HTTP_POST,syncApi);
  server.on("/api/history",HTTP_GET,historyApi);
  // "Send now" from the home page: skips the back-off after failures.
  server.on("/api/sync/now",HTTP_POST,[]{if(!protect())return;
    if(!syncOn){reply(409,"Invio al server disattivato","Sending to the server is off");return;}
    if(!syncBusy){syncFails=0;syncLastTry=0;syncDirty=true;syncErrCode=0;}
    uint32_t requestId=syncBusy?syncRequestId:syncRequestId+1;
    server.send(202,"application/json",String("{\"request_id\":")+requestId+",\"message\":\""+(english()?"Sending":"Invio in corso")+"\"}");});
  server.on("/api/litter",HTTP_POST,[]{if(!protect())return;litterAt=epochNow();prefs.putUInt("litterAt",litterAt);syncDirty=true;reply(200,"Aggiunta di lettiera registrata","Litter top-up recorded");});
  server.on("/api/bin/reset",HTTP_POST,[]{if(!protect())return;recordBag(epochNow());reply(200,"Cassetto svuotato: conteggio azzerato","Bin emptied: count reset");});
  server.on("/api/arm",HTTP_POST,[]{if(!protect())return;
    if(server.arg("enabled")!="0" && server.arg("enabled")!="1"){reply(400,"Parametro non valido","Invalid parameter");return;}
    armed=server.arg("enabled")=="1";armSince=millis();reply(200,armed?"Invii abilitati per 10 minuti; verifica i DP sulla tua revisione":"Invii disabilitati",
      armed?"Sending enabled for 10 minutes; check the DPs on your unit":"Sending disabled");});
  server.on("/api/query",HTTP_POST,[]{if(!protect())return;if(!online()){reply(409,"MCU offline","MCU offline");return;}sendFrame(8);reply(200,"Query inviata","Query sent");});
  server.on("/api/command",HTTP_POST,[]{if(!protect())return;String action=server.arg("action");
    if(action=="clean")writeDp(101,1,1);else if(action=="empty")writeDp(102,1,1);
    else if(action=="auto_on")writeDp(105,1,1);else if(action=="auto_off")writeDp(105,1,0);
    else if(action=="bag")writeDp(127,1,1);else if(action=="level")writeDp(126,1,1);
    else if(action=="odor_on")writeDp(129,1,1);else if(action=="odor_off")writeDp(129,1,0);
    else reply(400,"Comando non ammesso","Command not allowed");});
  server.on("/api/value",HTTP_POST,[]{if(!protect())return;uint32_t id,value;
    if(!parseUnsigned(server.arg("dp"),id)||!parseUnsigned(server.arg("value"),value)||
      (id!=117 && id!=118)||value>(id==117?60u:120u)){reply(400,"Intervallo valido: DP117 0-60; DP118 0-120 minuti","Valid range: DP117 0-60; DP118 0-120 minutes");return;}
    writeDp(uint8_t(id),2,value);});
  // New home Wi-Fi credentials, e.g. after changing router. Wrong ones bring the recovery network back.
  server.on("/api/wifi",HTTP_POST,[]{if(!protect())return;
    if(server.header("X-Tonepie-Ota")!=Config::OTA_PASSWORD){reply(403,"Password di aggiornamento errata","Wrong update password");return;}
    String ssid=server.arg("ssid"),password=server.arg("password");
    if(ssid.isEmpty() || ssid.length()>32 || password.length()<8 || password.length()>63){reply(400,"Nome rete fino a 32 caratteri, password da 8 a 63","Network name up to 32 characters, password 8 to 63");return;}
    prefs.putString("ssid",ssid);prefs.putString("wpass",password);
    reply(200,"Rete salvata: riavvio. Se non si collega entro 3 minuti riappare la rete Tonepie-Setup","Network saved: restarting. If it cannot connect within 3 minutes the Tonepie-Setup network comes back");delay(400);ESP.restart();});
  // Firmware update over the network: multipart upload, written straight to the spare app partition.
  server.on("/api/update",HTTP_POST,[]{
    if(!otaAllowed){reply(403,"Aggiornamento rifiutato: password o sessione non valide","Update refused: wrong password or session");return;}
    if(!otaOk){reply(500,String("Aggiornamento fallito: ")+Update.errorString(),String("Update failed: ")+Update.errorString());return;}
    reply(200,"Aggiornamento riuscito: riavvio in corso","Update done: restarting");delay(400);ESP.restart();
  },[]{
    HTTPUpload& upload=server.upload();
    if(upload.status==UPLOAD_FILE_START){
      otaAllowed=allowedHost() && server.header("X-Tonepie-Token")==token && server.header("X-Tonepie-Ota")==Config::OTA_PASSWORD;
      otaOk=false;if(!otaAllowed)return;
      armed=false;logLine("Aggiornamento firmware via rete avviato: invii disabilitati");
      otaOk=Update.begin(UPDATE_SIZE_UNKNOWN);
    }else if(upload.status==UPLOAD_FILE_WRITE){
      if(otaAllowed && otaOk && Update.write(upload.buf,upload.currentSize)!=upload.currentSize)otaOk=false;
    }else if(upload.status==UPLOAD_FILE_END){
      if(otaAllowed && otaOk)otaOk=Update.end(true); // verifies the image before it becomes bootable
    }else if(upload.status==UPLOAD_FILE_ABORTED){
      if(otaAllowed)Update.abort();otaOk=false;
    }
  });
  server.onNotFound([]{reply(404,"Risorsa non trovata","Not found");});server.begin();
}
void setup(){
  Serial.setTxBufferSize(1024);
  Serial.begin(115200); // UART0 on GPIO20/21 through onboard CH340.
  mcu.setRxBufferSize(4096);mcu.begin(Config::MCU_BAUD,SERIAL_8N1,Config::MCU_RX,Config::MCU_TX);
  char randomToken[33];snprintf(randomToken,sizeof(randomToken),"%08lx%08lx%08lx%08lx",(unsigned long)esp_random(),(unsigned long)esp_random(),(unsigned long)esp_random(),(unsigned long)esp_random());token=randomToken;
  WiFi.persistent(false);WiFi.mode(WIFI_STA);WiFi.setHostname(Config::HOSTNAME);WiFi.setAutoReconnect(true);
  loadStore();
  uint8_t mac[6];WiFi.macAddress(mac);char id[24];snprintf(id,sizeof(id),"tonepie-%02x%02x%02x",mac[3],mac[4],mac[5]);deviceId=id;
  xTaskCreate(syncWorker,"sync",12288,nullptr,1,&syncTask);
  WiFi.begin(wifiSsid.c_str(),wifiPassword.c_str());lastWifiTry=wifiSeen=millis();setupWeb();
  logLine(String("Tonepie ")+Config::FIRMWARE_VERSION+" / UART1 RX"+String(Config::MCU_RX)+" TX"+String(Config::MCU_TX)+" 115200 8N1 / log CH340");
  sendFrame(0);lastHbTx=millis();
}
void loop(){
  uint32_t now=millis();
  // Bound each drain so a noisy UART cannot starve Wi-Fi/watchdog service.
  for(size_t n=0;n<4096 && mcu.available();n++)parser.push(uint8_t(mcu.read()),millis());
  if(bin.reserved==BAG_WAIT_CLOCK && clockSynced())recordBag(epochNow(),true);
  parser.tick(millis());now=millis();
  if(heard && !online()){heard=false;invalidate();initState=Init::Heartbeat;logLine("Heartbeat scaduto: invii disabilitati");}
  if(uint32_t(now-lastHbTx)>=(online()?5000u:1000u)){sendFrame(0);lastHbTx=now;}
  if(online() && (initState==Init::Product||initState==Init::Mode) && uint32_t(now-lastInitTx)>=2000){sendFrame(initState==Init::Product?1:2);lastInitTx=now;}
  bool connected=WiFi.status()==WL_CONNECTED;
  if(connected && !wasWifi){wifiUpAt=now;logLine("Wi-Fi connesso: http://"+WiFi.localIP().toString());mdns=MDNS.begin(Config::HOSTNAME);if(mdns)MDNS.addService("http","tcp",80);
    // Clock for visit times and for the MCU's time request (1C), answered with local time once synced.
    if(!clockStarted){clockStarted=true;configTzTime(Config::TIMEZONE,Config::NTP_PRIMARY,Config::NTP_FALLBACK);}}
  if(!connected && wasWifi){armed=false;if(mdns)MDNS.end();mdns=false;logLine("Wi-Fi scollegato");}
  wasWifi=connected;
  // Recovery network: lets a phone reach the pages (firmware update, Wi-Fi settings) when the home Wi-Fi is gone.
  if(connected){
    wifiSeen=now;
    if(apOn && !WiFi.softAPgetStationNum()){WiFi.softAPdisconnect(true);WiFi.mode(WIFI_STA);apOn=false;logLine("Wi-Fi di casa tornato: rete di recupero spenta");}
  }else if(!apOn && uint32_t(now-wifiSeen)>=Config::AP_AFTER_MS){
    WiFi.mode(WIFI_AP_STA);apOn=WiFi.softAP(Config::AP_SSID,wifiPasswordForAp());wifiSeen=now;
    logLine(apOn?String("Wi-Fi di casa assente: rete di recupero ")+Config::AP_SSID+" su http://"+WiFi.softAPIP().toString():String("Rete di recupero non avviata"));
  }
  // Retrying makes the radio leave the recovery channel: not while someone is connected to it.
  if(!connected && !(apOn && WiFi.softAPgetStationNum()) && uint32_t(now-lastWifiTry)>=(apOn?60000u:15000u)){WiFi.reconnect();lastWifiTry=now;}
  // 2 = not connected. With 3 (router only) the MCU keeps its Wi-Fi LED blinking, so the
  // module reports the "connected" state a Tuya module would give once fully online.
  uint8_t network=connected?Config::NETWORK_CONNECTED:2;
  // Unacknowledged: three quick retries, then once a minute. The query follows the MCU's acknowledgement;
  // only the first attempt also schedules one, so an MCU that never acknowledges is still read.
  if(networkReported!=network)netTries=0;
  if(online() && initState==Init::Ready && (networkReported!=network || (!networkAck && uint32_t(now-lastNetTx)>=(netTries<3?2000u:60000u)))){
    networkReported=network;networkAck=false;lastNetTx=now;sendFrame(3,&network,1);
    if(!netTries++){queryScheduled=true;queryDue=now+500;}
  }
  if(queryScheduled && int32_t(now-queryDue)>=0){queryScheduled=false;if(online())sendFrame(8);}
  if(pending.active && uint32_t(now-pending.since)>=5000){pending.active=false;commandIt="Report atteso non ricevuto: esito sconosciuto (nessun reinvio automatico)";commandEn="Expected report not received: result unknown (no automatic resend)";logLine(commandIt);}
  if(armed && !isArmed())armed=false;
  serviceTracker(now);
  serviceSync(now);
  server.handleClient();delay(1);
}
