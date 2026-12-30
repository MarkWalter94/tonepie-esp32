#include "visit_archive.h"
#include <cassert>
#include <cstdio>
using namespace Archive;

static unsigned char bytes[SECTOR*PAGES];
struct Flash {
  bool read(unsigned pos,void* out,size_t n){
    assert(pos+n<=sizeof(bytes));memcpy(out,bytes+pos,n);return true;
  }
  bool write(unsigned pos,const void* in,size_t n){
    assert(pos+n<=sizeof(bytes) && blank(bytes+pos,n));memcpy(bytes+pos,in,n);return true;
  }
  bool erase(unsigned pos){
    assert(pos%SECTOR==0 && pos+SECTOR<=sizeof(bytes));memset(bytes+pos,255,SECTOR);return true;
  }
};
int main(){
  memset(bytes,255,sizeof(bytes));
  bytes[sizeof(bytes)-1]=0;
  Store<Flash> foreign;
  assert(!foreign.begin({}) && bytes[sizeof(bytes)-1]==0);
  bytes[sizeof(bytes)-1]=255;
  Store<Flash> store;
  assert(store.begin({}) && store.count==0);
  Litter::Settings cats{};cats.catCount=1;strcpy(cats.cats[0].name,"Ellie");
  Litter::Visit visit{};visit.flags=Litter::VISIT_MANUAL|Litter::VISIT_SENDING;
  visit.durationS=45;visit.weightG=4500;
  for(unsigned i=0;i<store.capacity;i++){
    visit.id=1+i%65535;visit.epoch=1700000000+i;
    assert(store.append(visit,cats));
  }
  assert(store.count==99968);
  Store<Flash> boot;
  assert(boot.begin({}) && boot.count==store.capacity && boot.end()==boot.count);
  Row row;char name[24];
  for(unsigned i=0;i<boot.count;i++){
    assert(boot.get(i,row,name) && row.epoch==visit.epoch-i && row.id==1+(boot.count-1-i)%65535);
    assert(row.grams==4500 && row.seconds==45 && row.flags==Litter::VISIT_MANUAL && !strcmp(name,"Ellie"));
  }
  assert(!boot.get(boot.count,row,name));
  visit.epoch++;visit.id++;
  assert(boot.append(visit,cats) && boot.count==store.capacity-ROWS+1);
  bytes[sizeof(Header)+sizeof(Row)]=0;
  Store<Flash> interrupted;
  assert(interrupted.begin({}) && interrupted.count==boot.count);
  assert(interrupted.append(visit,cats));
  strcpy(cats.cats[0].name,"Flipper");
  assert(interrupted.append(visit,cats));
  Store<Flash> last;
  assert(last.begin({}) && last.end()==store.capacity+3);
  assert(last.get(0,row,name) && !strcmp(name,"Flipper"));
  assert(last.get(1,row,name) && !strcmp(name,"Ellie"));
  puts("Archive OK: 99968 visits, wrap, reboot, torn record, name changes, foreign data.");
}
