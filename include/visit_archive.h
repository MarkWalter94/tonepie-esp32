#pragma once
#include "litter_logic.h"

// Append-only flash sectors. Names belong to the archived records, even after
// a cat is renamed or removed. Only the oldest sector is reclaimed on wrap.
namespace Archive {
constexpr unsigned SECTOR=4096, PAGES=352, ROWS=284;
constexpr uint32_t MAGIC=0x31565054; // TPV1
struct Header {
  uint32_t magic, sequence, first;
  char names[Litter::MAX_CATS][24];
  uint16_t crc;
};
struct Row {
  uint32_t epoch;
  uint16_t id, grams, seconds;
  int8_t cat;
  uint8_t flags;
  uint16_t crc;
} __attribute__((packed));
static_assert(sizeof(Header)==112 && sizeof(Row)==14 && sizeof(Header)+ROWS*sizeof(Row)<=SECTOR,"archive format");
inline uint16_t checksum(const void* ptr,size_t n){
  auto p=static_cast<const uint8_t*>(ptr);
  uint16_t c=0xffff;
  while(n--){
    c^=uint16_t(*p++)<<8;
    for(int i=0;i<8;i++)c=(c&0x8000)?(c<<1)^0x1021:c<<1;
  }
  return c;
}
inline bool blank(const void* ptr,size_t n){
  auto p=static_cast<const uint8_t*>(ptr);
  while(n--)if(*p++!=255)return false;
  return true;
}
inline bool valid(const Row& r){return r.id && r.crc==checksum(&r,offsetof(Row,crc));}

template<class Flash> class Store {
  Flash flash;
  uint16_t used[PAGES]{};
  uint32_t sequence=0;
  unsigned head=PAGES-1;
  Header current{};
  bool closed=false;
  bool fail(){ready=false;return false;}
public:
  bool ready=false;
  uint32_t count=0;
  uint32_t end()const{return current.first+used[head];}
  static constexpr uint32_t capacity=PAGES*ROWS;
  // Call once at boot. Unknown contents must never be formatted.
  bool begin(Flash f){
    flash=f;
    uint8_t buffer[512];
    for(unsigned i=0;i<PAGES;i++){
      Header h;
      if(!flash.read(i*SECTOR,&h,sizeof(h)))return false;
      if(blank(&h,sizeof(h))){
        for(unsigned j=0;j<SECTOR;j+=sizeof(buffer))
          if(!flash.read(i*SECTOR+j,buffer,sizeof(buffer)) || !blank(buffer,sizeof(buffer)))return false;
        continue;
      }
      if(h.magic!=MAGIC || !h.sequence || (h.sequence-1)%PAGES!=i ||
         h.crc!=checksum(&h,offsetof(Header,crc)))return false;
      if(h.sequence>sequence){head=i;sequence=h.sequence;current=h;}
      for(unsigned j=0;j<ROWS;){
        Row rows[32];
        unsigned n=ROWS-j>32?32:ROWS-j;
        if(!flash.read(i*SECTOR+sizeof(Header)+j*sizeof(Row),rows,n*sizeof(Row)))return false;
        unsigned k=0;
        while(k<n && valid(rows[k]))k++;
        j+=k;
        used[i]=j;
        if(k<n)break;
      }
      count+=used[i];
    }
    if(sequence && used[head]<ROWS){
      Row r;
      if(!flash.read(head*SECTOR+sizeof(Header)+used[head]*sizeof(Row),&r,sizeof(r)))return false;
      closed=!blank(&r,sizeof(r)); // interrupted write, resume in a fresh sector
    }
    ready=true;
    return true;
  }
  bool append(const Litter::Visit& v,const Litter::Settings& cats){
    if(!ready)return false;
    Header h{};
    for(int i=0;i<cats.catCount;i++)strncpy(h.names[i],cats.cats[i].name,23);
    if(!sequence || closed || used[head]==ROWS || memcmp(current.names,h.names,sizeof(h.names))){
      unsigned next=(head+1)%PAGES;
      h.first=end();h.magic=MAGIC;h.sequence=sequence+1;h.crc=checksum(&h,offsetof(Header,crc));
      if(!flash.erase(next*SECTOR) || !flash.write(next*SECTOR,&h,sizeof(h)))return fail();
      Header check;
      if(!flash.read(next*SECTOR,&check,sizeof(check)) || memcmp(&h,&check,sizeof(h)))return fail();
      count-=used[next];used[next]=0;head=next;current=h;sequence=h.sequence;closed=false;
    }
    Row r{v.epoch,v.id,v.weightG,v.durationS,v.cat,uint8_t(v.flags&~Litter::VISIT_SENDING),0};
    r.crc=checksum(&r,offsetof(Row,crc));
    unsigned pos=head*SECTOR+sizeof(Header)+used[head]*sizeof(Row);
    Row check;
    if(!flash.write(pos,&r,sizeof(r)) || !flash.read(pos,&check,sizeof(check)) || memcmp(&r,&check,sizeof(r)))return fail();
    used[head]++;count++;
    return true;
  }
  bool get(uint32_t offset,Row& r,char* name){
    if(offset>=count)return false;
    for(unsigned j=0;j<PAGES;j++){
      unsigned i=(head+PAGES-j)%PAGES;
      if(offset>=used[i]){offset-=used[i];continue;}
      unsigned pos=i*SECTOR+sizeof(Header)+(used[i]-1-offset)*sizeof(Row);
      if(!flash.read(pos,&r,sizeof(r)) || !valid(r))return false;
      name[0]=0;
      if(r.cat>=0 && r.cat<Litter::MAX_CATS &&
         !flash.read(i*SECTOR+offsetof(Header,names)+24*r.cat,name,24))return false;
      name[23]=0;
      return true;
    }
    return false;
  }
};
}
