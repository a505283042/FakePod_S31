#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Bounded RIFF/WAVE chunk traversal. Reader only sees tiny headers; data
// chunks are skipped by offset, including ID3 tags after the PCM data.
struct MediaRiffId3Range {
    uint64_t offset = 0;
    uint32_t size = 0;
};
inline uint32_t media_riff_le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1])<<8) | (uint32_t(p[2])<<16) | (uint32_t(p[3])<<24);
}
template<class ReadAt>
bool media_riff_find_id3(uint64_t file_size, ReadAt read_at, MediaRiffId3Range *out)
{
    if (!out) return false;
    *out={};
    uint8_t header[12]={};
    if (file_size<12 || !read_at(0,header,sizeof(header)) ||
        memcmp(header,"RIFF",4) || memcmp(header+8,"WAVE",4)) return false;
    const uint64_t end=8ULL+media_riff_le32(header+4);
    if (end<12 || end>file_size) return false;
    for (uint64_t off=12, count=0;off+8<=end && count<1024;++count) {
        uint8_t chunk[8]={};
        if (!read_at(off,chunk,sizeof(chunk))) return false;
        const uint32_t size=media_riff_le32(chunk+4);
        const uint64_t payload=off+8;
        const uint64_t padded=uint64_t(size)+(size&1U);
        if (padded>end-payload) return false;
        if (size>=10 && (!memcmp(chunk,"id3 ",4)||!memcmp(chunk,"ID3 ",4))) {
            uint8_t magic[3]={};
            if (!read_at(payload,magic,sizeof(magic))) return false;
            if (!memcmp(magic,"ID3",3)) { *out={payload,size}; return true; }
        }
        off=payload+padded;
    }
    return false;
}
