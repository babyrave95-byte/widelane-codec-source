#include "wlc2_stream.h"
#include <iostream>
#include <string>
#include <cstdint>
int main(int argc,char** argv){
 if(argc!=2){std::cerr<<"Usage: wlc2-inspect file.wlc\n";return 2;}
 wlc2fmt::StreamReader reader;std::string error;
 if(!reader.open(argv[1],error)){std::cerr<<"Cannot inspect WLC2FMT2: "<<error<<"\n";return 1;}
 std::cout<<"WLC2FMT2: "<<argv[1]<<"\n";
 size_t video=0,audio=0;
 for(const auto& s:reader.streams()){
  size_t packets=0;for(const auto& p:reader.index())if(p.stream_id==s.id)++packets;
  std::cout<<"Stream "<<s.id<<": ";
  if(s.kind==wlc2fmt::Kind::Video){
   ++video;std::cout<<"VIDEO "<<s.width<<"x"<<s.height<<" pixel_id="<<unsigned(s.pixel)
    <<" primaries="<<s.color.primaries<<" transfer="<<s.color.transfer;
  }else if(s.kind==wlc2fmt::Kind::Audio){
   ++audio;std::cout<<"AUDIO PCM format_id="<<unsigned(s.sample)
    <<" sample_rate="<<s.sample_rate<<" channels="<<s.channels
    <<" channel_mask=0x"<<std::hex<<s.channel_mask<<std::dec;
  }
  std::cout<<" timebase="<<s.time_num<<"/"<<s.time_den<<" packets="<<packets<<"\n";
 }
 std::cout<<"Summary: video_streams="<<video<<" audio_streams="<<audio
          <<" total_packets="<<reader.index().size()<<"\n";
 return 0;
}
