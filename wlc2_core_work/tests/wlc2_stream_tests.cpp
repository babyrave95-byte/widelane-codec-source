#include "wlc2_stream.h"
#include <iostream>
#include <fstream>
#include <cstdio>
#include <cstdlib>
using namespace wlc2fmt;
static void check(bool b,const std::string& why){if(!b){std::cerr<<"FAIL: "<<why<<"\n";std::exit(1);}}
int main(){
 const std::string path="wlc2_stream_test.wlc";std::string e;
 Stream v;v.id=1;v.kind=Kind::Video;v.width=16;v.height=8;v.pixel=Pixel::YUVA444P12;v.profile=Profile::Performance;v.planes={{16,8,32},{16,8,32},{16,8,32},{16,8,32}};v.color={9,16,9,1,1};v.hdr.mastering_present=true;v.hdr.max_luminance=10000000;
 Stream a;a.id=2;a.kind=Kind::Audio;a.time_den=48000;a.channels=8;a.sample_rate=48000;a.channel_mask=0x63f;
 StreamWriter w;check(w.open(path,{v,a},e),e);
 for(int i=0;i<120;++i){Packet p;p.stream_id=(i%3==0)?2u:1u;p.pts=i;p.duration=1;p.bytes.assign(4096,uint8_t(i));check(w.append(p,e),e);}
 check(w.close(e),e);
 StreamReader r;check(r.open(path,e),e);check(r.streams().size()==2,"streams");check(r.streams()[0].profile==Profile::Performance,"profile");check(r.index().size()==120,"index");
 check(r.streams()[0].hdr.max_luminance==10000000,"HDR");
 for(size_t i=0;i<120;++i){Packet p;check(r.packet(i,p,e),e);check(p.pts==int64_t(i)&&p.bytes.size()==4096&&p.bytes[0]==uint8_t(i),"payload");}
 size_t pos=r.seek_pts(1,65);check(pos==65,"seek to video PTS 65");
 pos=r.seek_pts(2,65);check(pos==63,"seek to audio PTS 63");
 r.close();
 {std::fstream f(path,std::ios::binary|std::ios::in|std::ios::out);f.seekp(-1,std::ios::end);char bad=0x7f;f.write(&bad,1);}
 check(r.open(path,e),"index scan after payload corruption");Packet bad;check(!r.packet(119,bad,e),"checksum rejection");r.close();
 std::remove(path.c_str());std::cout<<"PASS: streaming 120 packets, two streams, random access, PTS seek, corruption rejection\n";
}
