// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
namespace AraraDisc {
inline std::string SerialFromText(std::string_view text) {
    const auto upper=[](char c){return c>='a'&&c<='z'?char(c-'a'+'A'):c;};
    const auto alpha=[&](char c){return upper(c)>='A'&&upper(c)<='Z';};
    const auto digit=[](char c){return c>='0'&&c<='9';};
    std::string found;
    for(std::size_t i=0;i+9<text.size();++i){
        if(i&&(alpha(text[i-1])||digit(text[i-1])))continue;
        auto x=text.substr(i);
        if(!std::all_of(x.begin(),x.begin()+4,alpha)||(x[4]!='-'&&x[4]!='_'))continue;
        std::string prefix;
        for(unsigned k=0;k<4;++k)prefix+=upper(x[k]);
        constexpr std::array<std::string_view,18> prefixes{"SLUS","SCUS","SLES","SCES","SLPS","SCPS","SLPM","SCPM","SLKA","SCKA","SLAJ","SCAJ","SLAS","SCAS","PBPX","PAPX","TCES","SCCS"};
        if(std::find(prefixes.begin(),prefixes.end(),prefix)==prefixes.end())continue;
        std::string serial=prefix+"-";std::size_t j=5;
        for(unsigned n=0;n<5;++n){
            if(n==3&&j<x.size()&&x[j]=='.')++j;
            if(j>=x.size()||!digit(x[j]))break;
            serial+=x[j++];
        }
        if(serial.size()!=10||(j<x.size()&&(digit(x[j])||alpha(x[j]))))continue;
        if(!found.empty()&&found!=serial)return {};
        found=serial;
    }
    return found;
}
// Read bounded ISO9660 metadata through an independent disc reader.
template<class ReadSector>
std::string ReadSerial(ReadSector read_sector){
    std::array<unsigned char,2048> block{};
    const auto read=[&](std::uint64_t sector){return read_sector(sector,block);};
    const auto le=[](const unsigned char* p){
        return std::uint32_t(p[0])|(std::uint32_t(p[1])<<8)|(std::uint32_t(p[2])<<16)|(std::uint32_t(p[3])<<24);
    };
    if(!read(16)||block[0]!=1||std::string_view(reinterpret_cast<const char*>(block.data()+1),5)!="CD001"||block[156]<34)return {};
    const auto root=le(block.data()+158),len=le(block.data()+166);
    if(!len||len>1024*1024)return {};
    for(std::uint32_t i=0;i<(len+2047)/2048;++i){
        if(!read(std::uint64_t(root)+i))return {};
        const auto limit=std::min<std::uint32_t>(2048,len-i*2048);
        for(std::uint32_t off=0;off<limit;){
            const unsigned n=block[off];if(!n)break;
            if(n<34||n>limit-off)return {};
            const auto* e=block.data()+off;
            if(e[32]>n-33)return {};
            const std::string_view name(reinterpret_cast<const char*>(e+33),e[32]);
            if(!(e[25]&2)&&(name=="SYSTEM.CNF;1"||name=="SYSTEM.CNF")){
                const auto pos=le(e+2),bytes=le(e+10);
                if(!bytes||bytes>16384)return {};
                std::string cnf;
                for(std::uint32_t j=0;j<(bytes+2047)/2048;++j){
                    if(!read(std::uint64_t(pos)+j))return {};
                    cnf.append(reinterpret_cast<const char*>(block.data()),std::min<std::uint32_t>(2048,bytes-j*2048));
                }
                for(char& ch:cnf)if(ch>='a'&&ch<='z')ch=char(ch-'a'+'A');
                std::string_view lines=cnf;
                while(!lines.empty()){
                    const auto end=lines.find('\n');auto line=lines.substr(0,end);
                    lines=end==std::string_view::npos?std::string_view{}:lines.substr(end+1);
                    const auto first=line.find_first_not_of(" \t\r");
                    if(first==std::string_view::npos)continue;
                    line.remove_prefix(first);
                    if(!line.starts_with("BOOT2"))continue;
                    const auto eq=line.find('=');if(eq==std::string_view::npos)continue;
                    auto value=line.substr(eq+1);const auto dev=value.find_first_not_of(" \t");
                    if(dev==std::string_view::npos||!value.substr(dev).starts_with("CDROM0:"))continue;
                    return SerialFromText(value);
                }
                return {};
            }
            off+=n;
        }
    }
    return {};
}
}
