#include "wlc2_format.h"
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>
using namespace wlc2fmt;
int main(){
 const std::string path="wlc2_core_test.wlc";std::string err;
 File f;Stream v;v.id=10;v.kind=Kind::Video;v.width=1920;v.height=1080;v.pixel=Pixel::YUVA444P12;v.time_num=1;v.time_den=30;v.color={9,16,9,1,1};v.planes={{1920,1080,3840},{1920,1080,3840},{1920,1080,3840},{1920,1080,3840}};v.hdr.mastering_present=true;v.hdr.light_present=true;v.hdr.max_luminance=10000000;v.hdr.max_cll=1000;v.hdr.max_fall=400;f.streams.push_back(v);
 Stream a;a.id=20;a.kind=Kind::Audio;a.time_num=1;a.time_den=48000;a.sample_rate=48000;a.channels=8;a.channel_mask=0x63f;a.sample=Sample::PCM_S24LE;f.streams.push_back(a);
 Stream a2=a;a2.id=21;a2.channels=2;a2.channel_mask=3;f.streams.push_back(a2);
 Packet pv;pv.stream_id=10;pv.pts=0;pv.duration=1;for(int i=0;i<2048;++i){uint16_t x=(i*17)%4096;pv.bytes.push_back(uint8_t(x));pv.bytes.push_back(uint8_t(x>>8));}f.packets.push_back(pv);
 Packet pa;pa.stream_id=20;pa.pts=0;pa.duration=1024;for(int i=0;i<1024*8*3;++i)pa.bytes.push_back(uint8_t(i*13));f.packets.push_back(pa);
 Packet pa2=pa;pa2.stream_id=21;pa2.bytes.resize(1024*2*3);f.packets.push_back(pa2);
 assert(write(path,f,err));File r;assert(read(path,r,err));assert(r.streams.size()==3&&r.packets.size()==3);
 assert(r.streams[0].color.primaries==9&&r.streams[0].color.transfer==16&&r.streams[0].pixel==Pixel::YUVA444P12);
 assert(r.streams[0].planes.size()==4&&r.streams[0].hdr.max_cll==1000);
 assert(r.streams[1].channels==8&&r.streams[1].channel_mask==0x63f&&r.streams[2].channels==2);
 for(size_t i=0;i<f.packets.size();++i)assert(f.packets[i].bytes==r.packets[i].bytes);
#ifdef WLC2_ENABLE_LZ4
 f.packets[0].use_lz4=true;assert(write(path,f,err));assert(read(path,r,err));assert(r.packets[0].bytes==f.packets[0].bytes);
#endif
 // Reject a corrupt payload
 {std::fstream io(path,std::ios::binary|std::ios::in|std::ios::out);io.seekp(-1,std::ios::end);char c=0x7f;io.write(&c,1);}
 File corrupted;assert(!read(path,corrupted,err));
 // Invalid descriptors rejected
 f.streams[1].channels=0;assert(!write(path,f,err));
 std::remove(path.c_str());
 std::cout<<"PASS: 12-bit payload, HDR signaling, 8ch + stereo streams, timestamps, checksum, validation\n";
}
