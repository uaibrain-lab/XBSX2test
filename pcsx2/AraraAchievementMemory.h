// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
namespace AraraAchievementMemory {
using Sink = void (*)(void*, uint64_t, const uint32_t*, uint32_t);
struct Read { uint32_t address, width; };
inline std::mutex mutex;
inline std::string expected_hash;
inline uint32_t expected_crc=0;
inline std::vector<Read> reads;
inline Sink sink=nullptr;
inline void* context=nullptr;
inline bool matched=false;
inline bool suspended=false;
inline uint64_t epoch=0;
inline bool valid_hash(const std::string& h){
    if(h.size()!=32)return false;
    for(char c:h)if(!((c>='0'&&c<='9')||(c>='a'&&c<='f')))return false;
    return true;
}
inline bool Bind(const char* hash,uint32_t crc,const uint32_t* addresses,
                 const uint32_t* widths,uint32_t count,Sink cb,void* ctx){
    if(!hash||!crc||!addresses||!widths||!count||count>512||!cb)return false;
    std::string key(hash);if(!valid_hash(key))return false;
    std::vector<Read> list;list.reserve(count);
    for(uint32_t i=0;i<count;++i){
        auto w=widths[i];auto addr=addresses[i];
        if((w!=1&&w!=2&&w!=4)||uint64_t(addr)+w>32u*1024u*1024u)return false;
        list.push_back({addr,w});
    }
    std::lock_guard<std::mutex> guard(mutex);
    if(sink)return false;
    expected_hash=std::move(key);expected_crc=crc;reads=std::move(list);
    matched=false;suspended=false;context=ctx;sink=cb;++epoch;return true;
}
inline bool Enabled(){std::lock_guard<std::mutex> guard(mutex);return sink!=nullptr;}
inline void Invalidate(){
    std::lock_guard<std::mutex> guard(mutex);matched=false;++epoch;
}
inline void Identify(const std::string& hash,uint32_t crc){
    std::lock_guard<std::mutex> guard(mutex);
    matched=sink&&crc==expected_crc&&hash==expected_hash;++epoch;
}
// Force a new evaluation baseline after reset/load, without dropping a valid identity.
inline void Discontinuity(){std::lock_guard<std::mutex> guard(mutex);++epoch;}
inline void Suspend(bool value){std::lock_guard<std::mutex> guard(mutex);if(suspended!=value){suspended=value;++epoch;}}
inline void Frame(const uint8_t* ram,uint32_t size) noexcept{
    try{
        std::lock_guard<std::mutex> guard(mutex);
        if(!sink||!matched||suspended||!ram)return;
        std::array<uint32_t,512> values{};
        for(std::size_t i=0;i<reads.size();++i){
            const auto r=reads[i];
            if(uint64_t(r.address)+r.width>size)return;
            for(uint32_t j=0;j<r.width;++j)
                values[i]|=uint32_t(ram[r.address+j])<<(j*8);
        }
        sink(context,epoch,values.data(),static_cast<uint32_t>(reads.size()));
    }catch(...){/* optional achievement feature must not interrupt guest */}
}
inline void Clear(){
    std::lock_guard<std::mutex> guard(mutex);
    sink=nullptr;context=nullptr;matched=false;suspended=false;reads.clear();expected_hash.clear();expected_crc=0;++epoch;
}
}
