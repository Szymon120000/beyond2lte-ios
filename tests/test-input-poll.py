#!/usr/bin/env python3
"""Run the actual B2LInput::poll body with a scripted sec_ts bus and real parser."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parents[1];arm=root/'xnu-overlay/iokit/Kernel/arm'
s=(arm/'B2LInput.cpp').read_text();body=s[s.index('void B2LInput::poll('):s.index('void B2LInput::stop(')]
pre=r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>
#include <array>
#include <tuple>
#include <algorithm>
#include <cstdarg>
extern "C" {
#include "B2LSecTsParser.h"
}
struct OSObject{};
struct IOTimerEventSource{unsigned ms=0;void setTimeoutMS(unsigned n){ms=n;}};
static uint64_t tick=1;
static std::vector<std::tuple<int,int,int,int>> delivered;
void b2l_hid_key(int,int){}
void b2l_hid_touch(int f,int d,int x,int y){delivered.emplace_back(f,d,x,y);}
void b2l_power_request_recovery(const char*){};
void IOLog(const char*,...){}
void b2l_diag_record(const char*,...){}
static int shotRequests=0;
int b2l_manual_shot_request(void){++shotRequests;return 0;}
using Event=std::array<uint8_t,8>;
struct Read{uint8_t cmd;std::vector<uint8_t> bytes;bool ok;};
static Event event(unsigned action,unsigned x,unsigned y,unsigned remaining){
 Event e={};e[0]=(action<<6)|4;e[1]=x>>4;e[2]=y>>4;e[3]=((x&15)<<4)|(y&15);e[6]=1;e[7]=remaining;return e;
}
class B2LInput:public OSObject{
public:
 alignas(uint32_t) uint8_t backing[128]={};uint8_t*gpio=backing;
 bool stable[4]={},candidate[4]={},touch=true;
 unsigned debounce[4]={},failures=0,keyLogs=0;
 B2L_SEC_TS_POINTER pointer={};
 uint64_t pollCount=0,eventCount=0,updateCount=0,bulkCount=0,transferFailures=0;
 uint64_t lastPollStart=0,lastDiagnostic=0,maxPollGapUS=0,maxPollWorkUS=0,chordStart=0;
 uint64_t volumeDownStart=0;bool volumeShotSent=false;
 unsigned maxPending=0,quiesced=0;
 unsigned rawLogs=0,statusLogs=0,statusRawLogs=0,clears=0;
 uint64_t lastResetUS=0;
 uint64_t idCounts[4]={0,0,0,0};
 uint64_t statusCounts[5]={0,0,0,0,0};
 unsigned initAttempts=0,initCalls=0;bool initPending=false;uint64_t nextInitUS=0;
 uint64_t transferTimeUS=0,maxTransferUS=0;
 std::vector<Read> script;size_t next=0;
 B2LInput(){memset(backing,0xff,sizeof(backing));}
 static uint64_t uptimeUS(){return tick++;}
 void quiesce(){quiesced++;}
 bool command(uint8_t cmd,uint8_t*out,unsigned n){
  assert(n&&n<=256&&next<script.size());const auto&r=script[next++];assert(r.cmd==cmd&&r.bytes.size()==n);
  if(r.ok)memcpy(out,r.bytes.data(),n);return r.ok;
 }
 bool writeCommand(uint8_t *data,unsigned n){assert(n==1&&data[0]==0x62);return true;}
 void add(uint8_t cmd,const std::vector<Event>&events,bool ok=true){
  Read r={cmd,{},ok};for(auto&e:events)r.bytes.insert(r.bytes.end(),e.begin(),e.end());script.push_back(r);
 }
 void initializeTouch(){assert(initPending&&uptimeUS()>=nextInitUS);++initCalls;++initAttempts;initPending=false;touch=true;}
 static void poll(OSObject*,IOTimerEventSource*);
};
'''
post=r'''
int main(){
 IOTimerEventSource timer;
 {B2LInput s;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);assert(s.next==1&&!s.eventCount&&timer.ms==20);}
 // Deferred retry runs after its deadline and preserves the GPIO/poll cadence.
 {B2LInput s;s.touch=false;s.initPending=true;s.nextInitUS=tick+1000000;
  B2LInput::poll(&s,&timer);assert(!s.initCalls&&s.initPending&&timer.ms==20);
  tick=s.nextInitUS;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);
  assert(s.initCalls==1&&s.touch&&!s.initPending&&s.next==1&&timer.ms==20);
 }
 // Preserve a press, 29 moves and release in chronological order using 2 bus commands.
 {B2LInput s;delivered.clear();std::vector<Event> bulk;
  s.add(0x60,{event(1,100,200,30)});
  for(unsigned i=0;i<29;i++)bulk.push_back(event(2,101+i,201+i,29-i));
  bulk.push_back(event(3,140,240,0));s.add(0x61,bulk);
  B2LInput::poll(&s,&timer);assert(s.next==2&&s.eventCount==31&&s.updateCount==31&&s.bulkCount==1);
  assert(delivered.size()==31&&std::get<1>(delivered.front())==1&&std::get<1>(delivered.back())==0);
  assert(std::get<2>(delivered[1])==101&&std::get<2>(delivered[29])==129&&!s.pointer.Active);
 }
 // y771: left_event is five bits and 31 is the overflow signal.  Clear the
 // stack and release the contact instead of reading 31 stale records.
 {B2LInput s;delivered.clear();s.pointer.Active=1;s.pointer.X=10;s.pointer.Y=20;
  s.add(0x60,{event(1,100,200,31)});
  B2LInput::poll(&s,&timer);assert(s.eventCount==1&&s.maxPending==31&&s.clears==1&&s.next==1&&s.touch&&!s.failures);
  assert(!s.pointer.Active&&delivered.size()==1&&std::get<1>(delivered[0])==0);
 }
 // Bit 5 of byte 7 is max_energy_flag, not the 32's bit of the count.  A
 // strong touch with no backlog must deliver normally, not look like overflow.
 {B2LInput s;delivered.clear();
  Event strong=event(1,100,200,0);strong[7]|=0x20;
  s.add(0x60,{strong});
  B2LInput::poll(&s,&timer);assert(s.next==1&&s.clears==0&&s.bulkCount==0&&s.maxPending==0);
  assert(delivered.size()==1&&std::get<1>(delivered[0])==1&&s.pointer.Active);
 }
 // Phone 2 reports ttype 6 (WET) for ordinary presses.  y771 accepts NORMAL,
 // PALM, WET and GLOVE, so a WET press/move/release must be delivered.
 {B2LInput s;delivered.clear();
  Event press=event(1,100,200,2);press[6]|=0x40;press[7]|=0x80;   // ttype_3_2=1,ttype_1_0=2
  Event move=event(2,110,210,1);move[6]|=0x40;move[7]|=0x80;
  Event rel=event(3,110,210,0);
  s.add(0x60,{press});s.add(0x61,{move,rel});
  B2LInput::poll(&s,&timer);
  assert(s.updateCount==3&&delivered.size()==3&&!s.pointer.Active);
  assert(std::get<1>(delivered[0])==1&&std::get<1>(delivered[2])==0&&std::get<2>(delivered[1])==110);
 }
 // ESD status reinitialises the IC instead of being ignored.
 {B2LInput s;delivered.clear();tick=2000000;
  Event esd={};esd[0]=1|(1<<2);esd[1]=2;   // eid=1, stype=ERR, status_id=ESD
  s.add(0x60,{esd});
  B2LInput::poll(&s,&timer);assert(!s.touch&&s.initPending&&s.initAttempts==0&&s.next==1);
 }
 // Queue-full status drops a contact whose release may have been lost.
 {B2LInput s;delivered.clear();s.pointer.Active=1;s.pointer.X=10;s.pointer.Y=20;
  Event full={};full[0]=1|(1<<2);full[1]=1; // eid=1, stype=ERR, status_id=QUEUE_FULL
  s.add(0x60,{full});
  B2LInput::poll(&s,&timer);assert(!s.pointer.Active&&delivered.size()==1&&std::get<1>(delivered[0])==0);
 }
 // First event survives a failed bulk read. No uninitialized bulk bytes dispatched.
 {B2LInput s;delivered.clear();s.add(0x60,{event(1,10,20,1)});s.add(0x61,{event(3,10,20,0)},false);
  B2LInput::poll(&s,&timer);assert(delivered.size()==1&&s.pointer.Active&&s.failures==1&&s.transferFailures==1);
  s.add(0x60,{event(3,10,20,0)});B2LInput::poll(&s,&timer);assert(delivered.size()==2&&!s.pointer.Active&&!s.failures);
 }
 // Existing three-consecutive-failure cutoff releases contact once, leaves GPIO alive.
 {B2LInput s;delivered.clear();s.add(0x60,{event(1,10,20,0)});B2LInput::poll(&s,&timer);
  for(unsigned i=0;i<3;i++){s.add(0x60,{Event{}},false);B2LInput::poll(&s,&timer);}
  assert(!s.touch&&s.transferFailures==3&&s.quiesced==1&&delivered.size()==2&&std::get<1>(delivered.back())==0);
  B2LInput::poll(&s,&timer);assert(s.next==4&&timer.ms==20);
 }
 // Diagnostics expose scheduling gaps without changing GPIO debounce cadence.
 {B2LInput s;s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);tick+=75000;
  s.add(0x60,{Event{}});B2LInput::poll(&s,&timer);assert(s.maxPollGapUS>=75000&&s.maxPollWorkUS&&timer.ms==20);}
  // Volume Down held for 1.5 s requests one capture; the key still passes
  // through and the request is not repeated while the same hold continues.
  {B2LInput s;shotRequests=0;
   s.backing[0x44]|=1u<<4;                 /* power up */
   s.backing[4]|=(1u<<3)|(1u<<6);          /* volume up and home up */
   s.backing[4]&=~(1u<<4);                 /* volume down pressed */
   s.add(0x60,{Event{}});s.add(0x60,{Event{}});s.add(0x60,{Event{}});s.add(0x60,{Event{}});
   B2LInput::poll(&s,&timer);B2LInput::poll(&s,&timer);assert(!shotRequests);
   tick+=1500000;B2LInput::poll(&s,&timer);assert(shotRequests==1);
   tick+=1500000;B2LInput::poll(&s,&timer);assert(shotRequests==1);
  }
  // A short Volume Down press releases before the threshold: no capture.
  {B2LInput s;shotRequests=0;
   s.backing[0x44]|=1u<<4;s.backing[4]|=(1u<<3)|(1u<<6);
   s.backing[4]&=~(1u<<4);
   for(unsigned i=0;i<6;i++)s.add(0x60,{Event{}});
   B2LInput::poll(&s,&timer);B2LInput::poll(&s,&timer);assert(!shotRequests);
   s.backing[4]|=1u<<4;                    /* volume down released */
   B2LInput::poll(&s,&timer);B2LInput::poll(&s,&timer);
   tick+=1500000;B2LInput::poll(&s,&timer);assert(!shotRequests);
  }
}
'''
with tempfile.TemporaryDirectory(prefix='b2l-input-poll-') as td:
 p=Path(td);(p/'test.cpp').write_text(pre+body+post)
 subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(arm),'-c',str(arm/'B2LSecTsParser.c'),'-o',str(p/'parser.o')],check=True)
 subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(arm),str(p/'test.cpp'),str(p/'parser.o'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
print('actual poll + real parser: FIFO ordering, 32-record bound, overflow clear, ESD/queue-full status, partial failure, cutoff, timing PASS')
