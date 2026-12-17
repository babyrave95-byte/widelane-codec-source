#include "wlc2_format.h"
#include "wlc2_predict.h"
#include <algorithm>
#include <fstream>
#include <unordered_set>
#include <limits>
#include <cstdio>
#ifdef WLC2_ENABLE_LZ4
#include <lz4.h>
#endif
namespace wlc2fmt {
namespace {
constexpr uint32_t MAX_STREAMS=128, MAX_PACKETS=uint32_t(PACKET_COUNT_MAX), MAX_PACKET=256*1024*1024;
void u8(std::ostream& o,uint8_t x){o.put(static_cast<char>(x));}
void u16(std::ostream& o,uint16_t x){for(int i=0;i<2;++i)u8(o,uint8_t(x>>(8*i)));}
void u32(std::ostream& o,uint32_t x){for(int i=0;i<4;++i)u8(o,uint8_t(x>>(8*i)));}
void u64(std::ostream& o,uint64_t x){for(int i=0;i<8;++i)u8(o,uint8_t(x>>(8*i)));}
bool r8(std::istream& f,uint8_t& x){int c=f.get();if(c==EOF)return false;x=uint8_t(c);return true;}
bool r16(std::istream& f,uint16_t& x){x=0;for(int i=0;i<2;++i){uint8_t b;if(!r8(f,b))return false;x|=uint16_t(b)<<(8*i);}return true;}
bool r32(std::istream& f,uint32_t& x){x=0;for(int i=0;i<4;++i){uint8_t b;if(!r8(f,b))return false;x|=uint32_t(b)<<(8*i);}return true;}
bool r64(std::istream& f,uint64_t& x){x=0;for(int i=0;i<8;++i){uint8_t b;if(!r8(f,b))return false;x|=uint64_t(b)<<(8*i);}return true;}
uint32_t hash(const std::vector<uint8_t>& b){uint32_t h=2166136261u;for(uint8_t v:b){h^=v;h*=16777619u;}return h;}
bool pixel_ok(Pixel p){return uint16_t(p)>=1&&uint16_t(p)<=PIXEL_MAX;}
bool sample_ok(Sample s){return uint16_t(s)>=1&&uint16_t(s)<=SAMPLE_MAX;}
bool validate(const File& f,std::string& e){
 if(f.streams.empty()||f.streams.size()>MAX_STREAMS||f.packets.size()>MAX_PACKETS){e="Invalid stream/packet count";return false;}
 std::unordered_set<uint32_t> ids;
 for(const auto& s:f.streams){
  if(!ids.insert(s.id).second||!s.time_num||!s.time_den){e="Duplicate stream ID or invalid timebase";return false;}
  if(s.kind==Kind::Video){if(!s.width||!s.height||s.width>16384||s.height>16384||!pixel_ok(s.pixel)||s.planes.empty()||s.planes.size()>4){e="Invalid video descriptor";return false;}}
  if(s.kind==Kind::Video){
    for(const auto& plane:s.planes){if(!plane.width||!plane.height||!plane.row_bytes||plane.width>s.width||plane.height>s.height||uint64_t(plane.row_bytes)*plane.height>MAX_PACKET){e="Invalid plane geometry";return false;}}
  }
  else if(s.kind==Kind::Audio){if(!s.sample_rate||s.sample_rate>384000||!s.channels||s.channels>64||!sample_ok(s.sample)){e="Invalid audio descriptor";return false;}}
  else{e="Unknown stream kind";return false;}
 }
 for(const auto& p:f.packets){if(!ids.count(p.stream_id)||p.bytes.size()>MAX_PACKET||p.duration<0){e="Invalid packet";return false;}}
 return true;
}
}
bool write(const std::string& path,const File& f,std::string& e){
 e.clear();if(!validate(f,e))return false;
 std::ofstream o(path,std::ios::binary|std::ios::trunc);if(!o){e="Cannot open output";return false;}
 o.write("WLC2FMT2",8);u32(o,2);u32(o,uint32_t(f.streams.size()));u64(o,uint64_t(f.packets.size()));
 for(const auto& s:f.streams){
  u32(o,s.id);u8(o,uint8_t(s.kind));u8(o,uint8_t(s.profile));u16(o,0);u32(o,s.time_num);u32(o,s.time_den);
  u32(o,s.width);u32(o,s.height);u16(o,uint16_t(s.pixel));
  u16(o,s.color.primaries);u16(o,s.color.transfer);u16(o,s.color.matrix);u16(o,s.color.range);u16(o,s.color.chroma_location);
  u32(o,s.sample_rate);u16(o,uint16_t(s.sample));u16(o,s.channels);u64(o,s.channel_mask);
  u8(o,uint8_t(s.planes.size()));
  for(const auto& pl:s.planes){u32(o,pl.width);u32(o,pl.height);u32(o,pl.row_bytes);}
  u8(o,s.hdr.mastering_present?1:0);u8(o,s.hdr.light_present?1:0);
  for(int j=0;j<3;++j){u16(o,s.hdr.primaries_x[j]);u16(o,s.hdr.primaries_y[j]);}
  u16(o,s.hdr.white_x);u16(o,s.hdr.white_y);u32(o,s.hdr.max_luminance);u32(o,s.hdr.min_luminance);
  u16(o,s.hdr.max_cll);u16(o,s.hdr.max_fall);
 }
 for(const auto& p:f.packets){
  std::vector<uint8_t> stored=p.bytes;uint8_t codec=0;
#ifdef WLC2_ENABLE_LZ4
  if(p.use_lz4 && !p.bytes.empty()){
   int bound=LZ4_compressBound(int(p.bytes.size()));std::vector<char> temp(size_t(bound),0);
   int n=LZ4_compress_default(reinterpret_cast<const char*>(p.bytes.data()),temp.data(),int(p.bytes.size()),bound);
   if(n>0 && size_t(n)<p.bytes.size()){stored.assign(temp.begin(),temp.begin()+n);codec=1;}
  }
#else
  if(p.use_lz4){e="LZ4 support not compiled";return false;}
#endif
  u32(o,p.stream_id);u64(o,uint64_t(p.pts));u64(o,uint64_t(p.duration));u8(o,codec);
  u32(o,uint32_t(p.bytes.size()));u32(o,uint32_t(stored.size()));u32(o,hash(p.bytes));
  if(!stored.empty())o.write(reinterpret_cast<const char*>(stored.data()),std::streamsize(stored.size()));
 }
 if(!o){e="Write failed";return false;}return true;
}
bool read(const std::string& path,File& result,std::string& e){
 e.clear();std::ifstream in(path,std::ios::binary);if(!in){e="Cannot open input";return false;}
 char magic[8]{};in.read(magic,8);uint32_t version=0,ns=0;uint64_t np=0;
 if(!in||std::string(magic,8)!="WLC2FMT2"||!r32(in,version)||version!=2||!r32(in,ns)||!r64(in,np)||!ns||ns>MAX_STREAMS||np>MAX_PACKETS){e="Invalid file header";return false;}
 File f;f.streams.reserve(ns);
 for(uint32_t i=0;i<ns;++i){Stream s;uint8_t kind=0,res=0;uint16_t pad=0,pix=0,sample=0;
  if(!r32(in,s.id)||!r8(in,kind)||!r8(in,res)||!r16(in,pad)||!r32(in,s.time_num)||!r32(in,s.time_den)||!r32(in,s.width)||!r32(in,s.height)||!r16(in,pix)||!r16(in,s.color.primaries)||!r16(in,s.color.transfer)||!r16(in,s.color.matrix)||!r16(in,s.color.range)||!r16(in,s.color.chroma_location)||!r32(in,s.sample_rate)||!r16(in,sample)||!r16(in,s.channels)||!r64(in,s.channel_mask)){e="Truncated stream directory";return false;}
  if(res>1||pad){e="Unsupported reserved bits";return false;}
  s.kind=Kind(kind);s.profile=Profile(res);s.pixel=Pixel(pix);s.sample=Sample(sample);
  uint8_t nplanes=0,master=0,light=0;
  if(!r8(in,nplanes)||nplanes>4){e="Invalid plane count";return false;}
  for(uint8_t j=0;j<nplanes;++j){Plane pl;if(!r32(in,pl.width)||!r32(in,pl.height)||!r32(in,pl.row_bytes)){e="Truncated plane";return false;}s.planes.push_back(pl);}
  if(!r8(in,master)||!r8(in,light)||master>1||light>1){e="Invalid HDR flags";return false;}
  s.hdr.mastering_present=master;s.hdr.light_present=light;
  for(int j=0;j<3;++j){if(!r16(in,s.hdr.primaries_x[j])||!r16(in,s.hdr.primaries_y[j])){e="Truncated mastering primaries";return false;}}
  if(!r16(in,s.hdr.white_x)||!r16(in,s.hdr.white_y)||!r32(in,s.hdr.max_luminance)||!r32(in,s.hdr.min_luminance)||!r16(in,s.hdr.max_cll)||!r16(in,s.hdr.max_fall)){e="Truncated HDR metadata";return false;}
  f.streams.push_back(s);
 }
 f.packets.reserve(size_t(np));
 for(uint64_t i=0;i<np;++i){Packet p;uint64_t pts=0,dur=0;uint32_t raw=0,stored=0,sum=0;uint8_t codec=0;
  if(!r32(in,p.stream_id)||!r64(in,pts)||!r64(in,dur)||!r8(in,codec)||!r32(in,raw)||!r32(in,stored)||!r32(in,sum)||raw>MAX_PACKET||stored>MAX_PACKET||codec>2){e="Invalid packet header";return false;}
  p.pts=int64_t(pts);p.duration=int64_t(dur);
  std::vector<uint8_t> packed(stored);if(stored)in.read(reinterpret_cast<char*>(packed.data()),stored);
  if(!in){e="Truncated packet";return false;}
  if(codec==0){if(raw!=stored){e="Raw packet length mismatch";return false;}p.bytes=std::move(packed);}
  else {
#ifdef WLC2_ENABLE_LZ4
   if(raw==0 || stored==0){e="Invalid compressed packet";return false;}
   if(codec==2){
    const auto s=std::find_if(f.streams.begin(),f.streams.end(),[&](const Stream& x){return x.id==p.stream_id;});
    if(s==f.streams.end()||s->kind!=Kind::Video||!predict_decode(*s,packed.data(),packed.size(),p.bytes,raw)){e="Damaged video packet";return false;}
   } else {
   p.bytes.resize(raw);
   int decoded=LZ4_decompress_safe(reinterpret_cast<const char*>(packed.data()),reinterpret_cast<char*>(p.bytes.data()),int(stored),int(raw));
   if(decoded!=int(raw)){e="LZ4 decompression failed";return false;}
   }
#else
   e="File requires LZ4 support";return false;
#endif
  }
  if(hash(p.bytes)!=sum){e="Packet checksum mismatch";return false;}
  f.packets.push_back(std::move(p));
 }

 if(in.peek()!=EOF){e="Trailing data";return false;}
 if(!validate(f,e)) return false;
 result=std::move(f);
 return true;
}
}
