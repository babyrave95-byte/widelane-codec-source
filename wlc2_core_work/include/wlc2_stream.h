#pragma once
#include "wlc2_format.h"
#include <atomic>
#include <cstdint>
#include <fstream>
#include <string>
#include <vector>
namespace wlc2fmt {
struct IndexEntry { uint32_t stream_id=0; int64_t pts=0; uint64_t offset=0; };
// WLC2FMT2 streaming reader/writer. Index is built by scanning packet headers,
// so memory use scales with packet count, not video payload size.
class StreamWriter {
 std::ofstream out_; std::vector<Stream> streams_; uint64_t count_=0;
 std::string path_; bool failed_=false;
public:
 bool open(const std::string& path,const std::vector<Stream>& streams,std::string& error);
 bool append(const Packet& packet,std::string& error);
 bool close(std::string& error);
};
class StreamReader {
 std::atomic<uint64_t> payload_bytes_read_{0};
 std::ifstream in_; std::vector<Stream> streams_; std::vector<IndexEntry> index_;
public:
 bool open(const std::string& path,std::string& error);
 void close();
 uint64_t payload_bytes_read() const { return payload_bytes_read_.load(std::memory_order_relaxed); }
 const std::vector<Stream>& streams() const {return streams_;}
 const std::vector<IndexEntry>& index() const {return index_;}
 // verify=false hoppar över kontrollsumman (realtidsuppspelning). Konvertering ska alltid verifiera.
 bool packet(size_t index,Packet& packet,std::string& error,bool verify=true);
 size_t seek_pts(uint32_t stream_id,int64_t pts) const;
};
}
