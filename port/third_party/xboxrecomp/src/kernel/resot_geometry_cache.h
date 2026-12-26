/* RE-SoT: exact, bounded native geometry reuse. GPU ranges belong to one
 * append-ring generation. Every index, layout/current value and source byte
 * is checked before reuse; hashes only select slots, never prove equality. */
#ifndef RESOT_GEOMETRY_CACHE_H
#define RESOT_GEOMETRY_CACHE_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#define RESOT_GEOMETRY_ENTRIES 2048
#define RESOT_GEOMETRY_BYTES (16u<<20)
#define RESOT_GEOMETRY_MAX_SOURCE (256u<<10)
typedef struct { uint32_t offset,bytes; } ResotGeometrySpan;
typedef struct {
    uint32_t primitive,inputs,stride,indices;
    uint32_t attributes[8][5],current[8][4];
    uint32_t spans;
    ResotGeometrySpan span[8];
} ResotGeometryKey;
typedef struct {
    ResotGeometryKey key;
    uint8_t *source;
    uint32_t bytes,generation,vertex_offset,index_offset,vertices,indices;
    uint32_t capacity; /* RE-SoT: allocated bytes of source, at least bytes */
    uint32_t miss_streak; /* RE-SoT (run 33): consecutive misses (nv2a_hw_native.inc raw layouts) */
    uint32_t full_frame;  /* RE-SoT (run 35): frame of the last full source compare (resot_geometry_match_probed) */
} ResotGeometryEntry;
typedef struct {
    ResotGeometryEntry entry[RESOT_GEOMETRY_ENTRIES];
    uint32_t bytes;
    uint64_t hits,misses,bypasses,saved_vertices,saved_bytes;
} ResotGeometryCache;
/* Merge interleaved streams so validation copies/compares their union once. */
static inline int resot_geometry_span(ResotGeometryKey *key,uint32_t offset,uint32_t bytes)
{
    uint64_t end=(uint64_t)offset+bytes;
    if(!bytes || end>UINT32_MAX) return 0;
    for(uint32_t i=0;i<key->spans;) {
        ResotGeometrySpan *s=&key->span[i];
        uint64_t other=(uint64_t)s->offset+s->bytes;
        if(offset<=other && s->offset<=end) {
            if(s->offset<offset) offset=s->offset;
            if(other>end) end=other;
            key->span[i]=key->span[--key->spans];
            continue;
        }
        i++;
    }
    if(key->spans==8) return 0;
    key->span[key->spans++]=(ResotGeometrySpan){offset,(uint32_t)(end-offset)};
    /* Stable ordering is part of full key comparison. */
    for(uint32_t i=1;i<key->spans;i++) for(uint32_t j=i;j && key->span[j].offset<key->span[j-1].offset;j--) {
        ResotGeometrySpan tmp=key->span[j]; key->span[j]=key->span[j-1]; key->span[j-1]=tmp;
    }
    for(uint32_t i=key->spans;i<8;i++) memset(&key->span[i],0,sizeof key->span[i]);
    return 1;
}
static inline uint32_t resot_geometry_source_bytes(const ResotGeometryKey *key)
{
    uint64_t bytes=(uint64_t)key->indices*2;
    for(uint32_t i=0;i<key->spans;i++) bytes+=key->span[i].bytes;
    return bytes<=RESOT_GEOMETRY_MAX_SOURCE?(uint32_t)bytes:0;
}
static inline ResotGeometryEntry *resot_geometry_slot(ResotGeometryCache *cache,const ResotGeometryKey *key,const uint16_t *indices)
{
    /* RE-SoT: by words, and at most about 64 indices spread over the list: the
     * hash only picks a slot, resot_geometry_match compares every byte. Byte by
     * byte over the key and every index was most of ng_geometry_find's 6% of the
     * executor's samples (retail, heavy scene, D3D12, 2026-11-02). */
    uint32_t hash=2166136261u,step=key->indices>64?key->indices/64:1;
    const uint32_t *w=(const uint32_t*)key;
#if defined(__SWITCH__) && defined(__ARM_FEATURE_CRC32)
    /* reT2T: eight bytes an instruction; indices by fours where the list is short, else 16 of the 64 spread places in fours */
    {
        const uint8_t *k=(const uint8_t*)key,*x=(const uint8_t*)indices; uint64_t v; uint32_t n=key->indices*2,at,jump=n>512?(n/64)&~7u:8;
        for(at=0;at+8<=sizeof *key;at+=8) { memcpy(&v,k+at,8); hash=__builtin_aarch64_crc32cx(hash,v); }
        for(at=0;at+8<=n;at+=jump) { memcpy(&v,x+at,8); hash=__builtin_aarch64_crc32cx(hash,v); }
        if(n>=8) { memcpy(&v,x+n-8,8); hash=__builtin_aarch64_crc32cx(hash,v); }
        else for(at=0;at<key->indices;at++) hash=__builtin_aarch64_crc32cw(hash,indices[at]);
        return &cache->entry[(hash^hash>>16)&(RESOT_GEOMETRY_ENTRIES-1)];
    }
#endif
    for(uint32_t i=0;i<sizeof *key/4;i++) hash=(hash^w[i])*16777619u;
    for(uint32_t i=0;i<key->indices;i+=step) hash=(hash^indices[i])*16777619u;
    if(key->indices) hash=(hash^indices[key->indices-1])*16777619u;
    return &cache->entry[hash&(RESOT_GEOMETRY_ENTRIES-1)];
}
static inline int resot_geometry_match(const ResotGeometryEntry *entry,const ResotGeometryKey *key,
                                      const uint16_t *indices,const uint8_t *memory,uint32_t generation)
{
    uint32_t at=key->indices*2;
    if(!entry->source || entry->generation!=generation || memcmp(&entry->key,key,sizeof *key) ||
       memcmp(entry->source,indices,at)) return 0;
    for(uint32_t i=0;i<key->spans;i++) {
        if(memcmp(entry->source+at,memory+key->span[i].offset,key->span[i].bytes)) return 0;
        at+=key->span[i].bytes;
    }
    return 1;
}
/* RE-SoT (run 35, Switch): resot_geometry_match with the resident meshes'
 * schedule (nv2a_hw_native.inc ng_resident_valid). Every hit compared the
 * whole vertex source with guest memory -- memcmp 13.4% of the executor's
 * samples in fights (console run 33 profile). Key and indices are compared in
 * full; the vertex bytes in full every `every` frames (staggered by entry), and
 * always for sources up to 1 KB; otherwise ten 64-byte probes, at the start,
 * the end and between. *missed counts full compares that found a change the
 * probes had passed the frame before. */
static inline int resot_geometry_match_probed(ResotGeometryEntry *entry,const ResotGeometryKey *key,
                                             const uint16_t *indices,const uint8_t *memory,uint32_t generation,
                                             uint32_t frame,uint32_t every,uint64_t *missed)
{
    uint32_t at=key->indices*2,total=0,full;
    if(!entry->source || entry->generation!=generation || memcmp(&entry->key,key,sizeof *key) ||
       memcmp(entry->source,indices,at)) return 0;
    for(uint32_t i=0;i<key->spans;i++) total+=key->span[i].bytes;
    full=every<=1 || total<=1024 || !entry->full_frame || frame-entry->full_frame>=2*every ||
         ((frame+(uint32_t)((uintptr_t)entry>>6))%every)==0;
    if(total>1024) {
        /* RE-SoT (safe cut 6): ask for all twenty probe lines first so their
         * cache misses overlap, then compare (same probes, same result). */
        for(uint32_t k=0;k<10;k++) {
            uint32_t pos=(uint32_t)((uint64_t)(total-64)*k/9),base=0,i=0;
            while(i<key->spans && pos>=base+key->span[i].bytes) base+=key->span[i++].bytes;
            if(i==key->spans) break;
            __builtin_prefetch(entry->source+at+pos); __builtin_prefetch(entry->source+at+pos+63);
            __builtin_prefetch(memory+key->span[i].offset+(pos-base));
            __builtin_prefetch(memory+key->span[i].offset+(pos-base)+63);
        }
        for(uint32_t k=0;k<10;k++) {
            uint32_t pos=(uint32_t)((uint64_t)(total-64)*k/9),base=0,i=0;
            while(i<key->spans && pos>=base+key->span[i].bytes) base+=key->span[i++].bytes;
            if(i==key->spans) break;
            {
                uint32_t off=pos-base,n=key->span[i].bytes-off<64?key->span[i].bytes-off:64;
                if(memcmp(entry->source+at+pos,memory+key->span[i].offset+off,n)) return 0;
            }
        }
        if(!full) return 1;
    }
    {
        uint32_t src=at;
        for(uint32_t i=0;i<key->spans;i++) {
            if(memcmp(entry->source+src,memory+key->span[i].offset,key->span[i].bytes)) {
                if(total>1024 && missed) (*missed)++;   /* the probes passed this change */
                return 0;
            }
            src+=key->span[i].bytes;
        }
    }
    entry->full_frame=frame;
    return 1;
}
static inline int resot_geometry_store(ResotGeometryCache *cache,ResotGeometryEntry *entry,const ResotGeometryKey *key,
                                      const uint16_t *indices,const uint8_t *memory)
{
    uint32_t bytes=resot_geometry_source_bytes(key),at=key->indices*2;
    if(!bytes || cache->bytes-entry->bytes+bytes>RESOT_GEOMETRY_BYTES) return 0;
    /* RE-SoT: grown to a power of two and kept: a slot shared by lists of
     * different sizes reallocated on every miss (realloc about 1.7% of the
     * executor's samples, retail, D3D12, 2026-11-02). The budget counts bytes. */
    if(bytes>entry->capacity) {
        uint32_t capacity=64;
        uint8_t *source;
        while(capacity<bytes) capacity*=2;
        source=(uint8_t*)realloc(entry->source,capacity);
        if(!source) return 0;
        entry->source=source; entry->capacity=capacity;
    }
    cache->bytes=cache->bytes-entry->bytes+bytes;
    entry->bytes=bytes;
    entry->full_frame=0; /* RE-SoT (run 35): the next match compares in full */
    entry->key=*key;
    memcpy(entry->source,indices,at);
    for(uint32_t i=0;i<key->spans;i++) {
        memcpy(entry->source+at,memory+key->span[i].offset,key->span[i].bytes);
        at+=key->span[i].bytes;
    }
    return 1;
}
static inline void resot_geometry_destroy(ResotGeometryCache *cache)
{
    for(uint32_t i=0;i<RESOT_GEOMETRY_ENTRIES;i++) free(cache->entry[i].source);
    memset(cache,0,sizeof *cache);
}
#endif
