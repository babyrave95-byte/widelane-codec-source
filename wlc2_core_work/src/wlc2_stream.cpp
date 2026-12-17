#include "wlc2_stream.h"
#include "wlc2_predict.h"
#include <algorithm>
#include <cstdio>
#include <limits>
#ifdef WLC2_ENABLE_LZ4
#include <lz4.h>
#endif
namespace wlc2fmt {
namespace {
constexpr uint32_t LIMIT=256u*1024u*1024u;
void w8(std::ostream& o,uint8_t x){o.put(char(x));}
void w32(std::ostream& o,uint32_t x){for(int i=0;i<4;++i)w8(o,uint8_t(x>>(8*i)));}
void w64(std::ostream& o,uint64_t x){for(int i=0;i<8;++i)w8(o,uint8_t(x>>(8*i)));}
bool r8(std::istream& f,uint8_t& x){int c=f.get();if(c==EOF)return false;x=uint8_t(c);return true;}
bool r32(std::istream& f,uint32_t& x){x=0;for(int i=0;i<4;++i){uint8_t b;if(!r8(f,b))return false;x|=uint32_t(b)<<(8*i);}return true;}
bool r64(std::istream& f,uint64_t& x){x=0;for(int i=0;i<8;++i){uint8_t b;if(!r8(f,b))return false;x|=uint64_t(b)<<(8*i);}return true;}
uint32_t hash(const std::vector<uint8_t>& b){uint32_t h=2166136261u;for(auto x:b){h^=x;h*=16777619u;}return h;}
// Reuse the canonical format serializer to generate/parse the stream directory.
// The temporary file is avoided by using a minimal in-memory stream directory here.
void w16(std::ostream& o,uint16_t x){w8(o,uint8_t(x));w8(o,uint8_t(x>>8));}
bool r16(std::istream& f,uint16_t& x){uint8_t a,b;if(!r8(f,a)||!r8(f,b))return false;x=uint16_t(a)|(uint16_t(b)<<8);return true;}
void write_stream(std::ostream& o,const Stream& s){
 w32(o,s.id);w8(o,uint8_t(s.kind));w8(o,uint8_t(s.profile));w16(o,0);w32(o,s.time_num);w32(o,s.time_den);
 w32(o,s.width);w32(o,s.height);w16(o,uint16_t(s.pixel));w16(o,s.color.primaries);w16(o,s.color.transfer);w16(o,s.color.matrix);w16(o,s.color.range);w16(o,s.color.chroma_location);
 w32(o,s.sample_rate);w16(o,uint16_t(s.sample));w16(o,s.channels);w64(o,s.channel_mask);w8(o,uint8_t(s.planes.size()));
 for(const auto& p:s.planes){w32(o,p.width);w32(o,p.height);w32(o,p.row_bytes);}
 w8(o,s.hdr.mastering_present?1:0);w8(o,s.hdr.light_present?1:0);
 for(int j=0;j<3;++j){w16(o,s.hdr.primaries_x[j]);w16(o,s.hdr.primaries_y[j]);}
 w16(o,s.hdr.white_x);w16(o,s.hdr.white_y);w32(o,s.hdr.max_luminance);w32(o,s.hdr.min_luminance);w16(o,s.hdr.max_cll);w16(o,s.hdr.max_fall);
}
bool read_stream(std::istream& f,Stream& s){
 uint8_t k=0,r=0,np=0,m=0,l=0;uint16_t reserved=0,pix=0,sample=0;
 if(!r32(f,s.id)||!r8(f,k)||!r8(f,r)||!r16(f,reserved)||r>1||reserved||!r32(f,s.time_num)||!r32(f,s.time_den)||!r32(f,s.width)||!r32(f,s.height)||!r16(f,pix)||!r16(f,s.color.primaries)||!r16(f,s.color.transfer)||!r16(f,s.color.matrix)||!r16(f,s.color.range)||!r16(f,s.color.chroma_location)||!r32(f,s.sample_rate)||!r16(f,sample)||!r16(f,s.channels)||!r64(f,s.channel_mask)||!r8(f,np)||np>4)return false;
 s.kind=Kind(k);s.profile=Profile(r);s.pixel=Pixel(pix);s.sample=Sample(sample);
 for(unsigned i=0;i<np;++i){Plane p;if(!r32(f,p.width)||!r32(f,p.height)||!r32(f,p.row_bytes))return false;s.planes.push_back(p);}
 if(!r8(f,m)||!r8(f,l)||m>1||l>1)return false;
 s.hdr.mastering_present=m;s.hdr.light_present=l;
 for(int j=0;j<3;++j)if(!r16(f,s.hdr.primaries_x[j])||!r16(f,s.hdr.primaries_y[j]))return false;
 return r16(f,s.hdr.white_x)&&r16(f,s.hdr.white_y)&&r32(f,s.hdr.max_luminance)&&r32(f,s.hdr.min_luminance)&&r16(f,s.hdr.max_cll)&&r16(f,s.hdr.max_fall);
}
bool descriptors_ok(const std::vector<Stream>& ss){
 if(ss.empty()||ss.size()>128)return false;
 for(size_t i=0;i<ss.size();++i){const auto& s=ss[i];if(!s.time_num||!s.time_den)return false;
  for(size_t j=0;j<i;++j)if(ss[j].id==s.id)return false;
  if(s.kind==Kind::Video){if(!s.width||!s.height||s.width>16384||s.height>16384||s.planes.empty()||s.planes.size()>4||uint16_t(s.pixel)<1||uint16_t(s.pixel)>PIXEL_MAX)return false;
   for(auto p:s.planes)if(!p.width||!p.height||!p.row_bytes||p.width>s.width||p.height>s.height||uint64_t(p.row_bytes)*p.height>LIMIT)return false;
  }else if(s.kind==Kind::Audio){if(!s.channels||s.channels>64||!s.sample_rate||s.sample_rate>384000||uint16_t(s.sample)<1||uint16_t(s.sample)>SAMPLE_MAX)return false;}else return false;
 }return true;
}
bool packet_header(std::istream& f,uint32_t& id,int64_t& pts,int64_t& duration,uint8_t& codec,uint32_t& raw,uint32_t& stored,uint32_t& sum){uint64_t a=0,b=0;
 if(!r32(f,id)||!r64(f,a)||!r64(f,b)||!r8(f,codec)||!r32(f,raw)||!r32(f,stored)||!r32(f,sum))return false;
 pts=int64_t(a);duration=int64_t(b);return codec<=2&&raw<=LIMIT&&stored<=LIMIT&&duration>=0&&(codec!=0||raw==stored);
}
}
bool StreamWriter::open(const std::string& path,const std::vector<Stream>& streams,std::string& error){
 error.clear();if(out_.is_open()){error="Writer already open";return false;}
 if(!descriptors_ok(streams)){error="Invalid streams";return false;}
 out_.open(path,std::ios::binary|std::ios::trunc);if(!out_){error="Cannot open output";return false;}
 path_=path;streams_=streams;count_=0;failed_=false;
 out_.write("WLC2FMT2",8);w32(out_,2);w32(out_,uint32_t(streams.size()));w64(out_,0);
 for(const auto& s:streams)write_stream(out_,s);
 if(!out_){error="Header write failed";failed_=true;return false;}return true;
}
bool StreamWriter::append(const Packet& p,std::string& error){
 error.clear();if(!out_||failed_){error="Writer not ready";return false;}
 if(p.bytes.size()>LIMIT||p.duration<0||count_>=PACKET_COUNT_MAX||std::none_of(streams_.begin(),streams_.end(),[&](const Stream& s){return s.id==p.stream_id;})){error="Invalid packet";return false;}
 std::vector<uint8_t> stored=p.bytes;uint8_t codec=0;
#ifdef WLC2_ENABLE_LZ4
 if(p.use_lz4&&!p.bytes.empty()){
  int bound=LZ4_compressBound(int(p.bytes.size()));std::vector<char> temp(size_t(bound),0);
  int n=LZ4_compress_default(reinterpret_cast<const char*>(p.bytes.data()),temp.data(),int(p.bytes.size()),bound);
  if(n>0&&size_t(n)<p.bytes.size()){stored.assign(temp.begin(),temp.begin()+n);codec=1;}
 }
 if(p.predict){
  const auto s=std::find_if(streams_.begin(),streams_.end(),[&](const Stream& x){return x.id==p.stream_id;});
  std::vector<uint8_t> predicted;
  if(s->kind==Kind::Video&&predict_encode(*s,p.bytes,predicted)&&predicted.size()<stored.size()){stored.swap(predicted);codec=2;}
 }
#else
 if(p.use_lz4||p.predict){error="LZ4 disabled";return false;}
#endif
 w32(out_,p.stream_id);w64(out_,uint64_t(p.pts));w64(out_,uint64_t(p.duration));w8(out_,codec);
 w32(out_,uint32_t(p.bytes.size()));w32(out_,uint32_t(stored.size()));w32(out_,hash(p.bytes));
 if(!stored.empty())out_.write(reinterpret_cast<const char*>(stored.data()),std::streamsize(stored.size()));
 if(!out_){failed_=true;error="Packet write failed";return false;}++count_;return true;
}
bool StreamWriter::close(std::string& error){
 error.clear();if(!out_.is_open()){error="Writer not open";return false;}
 if(failed_){out_.close();error="Writer failed";return false;}
 out_.seekp(16);w64(out_,count_);out_.flush();bool ok=bool(out_);out_.close();if(!ok)error="Finalize failed";return ok;
}
void StreamReader::close(){if(in_.is_open())in_.close();streams_.clear();index_.clear();}
bool StreamReader::open(const std::string& path,std::string& error){
 close();error.clear();in_.open(path,std::ios::binary);if(!in_){error="Cannot open file";return false;}
 char magic[8]{};in_.read(magic,8);uint32_t version=0,ns=0;uint64_t np=0;
 if(!in_||std::string(magic,8)!="WLC2FMT2"||!r32(in_,version)||version!=2||!r32(in_,ns)||!r64(in_,np)||ns==0||ns>128||np>PACKET_COUNT_MAX){error="Invalid header";close();return false;}
 for(uint32_t i=0;i<ns;++i){Stream s;if(!read_stream(in_,s)){error="Invalid stream directory";close();return false;}streams_.push_back(std::move(s));}
 if(!descriptors_ok(streams_)){error="Invalid stream descriptors";close();return false;}
 in_.seekg(0,std::ios::end);auto end=in_.tellg();in_.seekg(0,std::ios::beg);
 // Skip the exact directory by replaying header and descriptor parsing.
 in_.seekg(24,std::ios::beg);for(uint32_t i=0;i<ns;++i){Stream s;if(!read_stream(in_,s)){error="Truncated directory";close();return false;}}
 index_.reserve(size_t(np));
 for(uint64_t i=0;i<np;++i){auto offset=in_.tellg();uint32_t id=0,raw=0,stored=0,sum=0;int64_t pts=0,dur=0;uint8_t codec=0;
  if(offset<0||!packet_header(in_,id,pts,dur,codec,raw,stored,sum)||std::none_of(streams_.begin(),streams_.end(),[&](const Stream& s){return s.id==id;})){error="Invalid packet header";close();return false;}
  auto payload=in_.tellg();if(payload<0||uint64_t(end-payload)<stored){error="Truncated payload";close();return false;}
  index_.push_back({id,pts,uint64_t(offset)});in_.seekg(stored,std::ios::cur);
 }
 if(in_.tellg()!=end){error="Unexpected trailing bytes";close();return false;}return true;
}
bool StreamReader::packet(size_t i,Packet& p,std::string& error,bool verify){
 error.clear();if(i>=index_.size()){error="Packet index out of range";return false;}
 in_.clear();in_.seekg(std::streamoff(index_[i].offset),std::ios::beg);
 uint32_t id=0,raw=0,stored=0,sum=0;int64_t pts=0,dur=0;uint8_t codec=0;
 if(!packet_header(in_,id,pts,dur,codec,raw,stored,sum)){error="Invalid packet";return false;}
 std::vector<uint8_t> packed(stored);if(stored)in_.read(reinterpret_cast<char*>(packed.data()),stored);
 if(!in_){error="Truncated packet";return false;}
 payload_bytes_read_.fetch_add(stored,std::memory_order_relaxed);
 Packet tmp;tmp.stream_id=id;tmp.pts=pts;tmp.duration=dur;
 if(codec==0)tmp.bytes=std::move(packed);
 else {
#ifdef WLC2_ENABLE_LZ4
  if(!raw||!stored){error="Invalid compressed packet";return false;}
  if(codec==2){
   const auto s=std::find_if(streams_.begin(),streams_.end(),[&](const Stream& x){return x.id==id;});
   if(s==streams_.end()||s->kind!=Kind::Video||!predict_decode(*s,packed.data(),packed.size(),tmp.bytes,raw)){error="Damaged video packet";return false;}
   if(verify&&hash(tmp.bytes)!=sum){error="Checksum mismatch";return false;}
   p=std::move(tmp);return true;
  }
  tmp.bytes.resize(raw);int n=LZ4_decompress_safe(reinterpret_cast<const char*>(packed.data()),reinterpret_cast<char*>(tmp.bytes.data()),int(stored),int(raw));
  if(n!=int(raw)){error="LZ4 decode failed";return false;}
#else
  error="LZ4 unavailable";return false;
#endif
 }
 if(verify&&hash(tmp.bytes)!=sum){error="Checksum mismatch";return false;}p=std::move(tmp);return true;
}
size_t StreamReader::seek_pts(uint32_t id,int64_t pts) const {
 size_t found=index_.size();int64_t best=std::numeric_limits<int64_t>::min();
 for(size_t i=0;i<index_.size();++i)if(index_[i].stream_id==id&&index_[i].pts<=pts&&index_[i].pts>=best){best=index_[i].pts;found=i;}
 if(found!=index_.size())return found;
 for(size_t i=0;i<index_.size();++i)if(index_[i].stream_id==id)return i;
 return index_.size();
}
}
