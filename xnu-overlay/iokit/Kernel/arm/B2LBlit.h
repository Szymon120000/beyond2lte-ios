/* SPDX-License-Identifier: BSD-2-Clause */
#ifndef B2L_BLIT_H
#define B2L_BLIT_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
/* The source and destination extents are real mapped allocations. Never derive
 * memory bounds solely from userspace width/height. No resize or YUV fallback. */
struct b2l_blit_rect {
    uint32_t w, h;          /* clipped size in pixels */
    uint64_t src, dst;      /* byte offsets of the first copied pixel */
};

/* Copy one row to memory that may be Device or write-combined.  The kernel
 * memmove finishes with an overlapping wide store; when the row length is not a
 * multiple of the store width (display zoom presents 1125*4-byte rows) that
 * store lands on a 4-byte-aligned address and faults.  Issue a wide store only
 * where the destination is aligned for it and finish with narrower stores.
 * Callers do not normally overlap source and destination; the backward branch
 * keeps memmove semantics if one ever does. */
static inline void b2l_copy_row(void *dstp,const void *srcp,size_t n)
{
    uint8_t *d=(uint8_t*)dstp;
    const uint8_t *s=(const uint8_t*)srcp;
    if(d>s&&d<s+n){
        for(size_t i=n;i>0;--i)d[i-1]=s[i-1];
        return;
    }
    size_t i=0;
    while(i<n&&((uintptr_t)(d+i)&7)){d[i]=s[i];++i;}
    for(;i+8<=n;i+=8){uint64_t v;memcpy(&v,s+i,8);*(volatile uint64_t*)(d+i)=v;}
    for(;i<n;++i)d[i]=s[i];
}

/* Validate and clip one copy; 1 with *r filled, 0 when nothing may be copied. */
static inline int b2l_blit_clip(uint64_t dbytes,uint32_t dw,uint32_t dh,uint32_t ds,
    uint64_t sbytes,uint32_t sw,uint32_t sh,uint32_t ss,uint32_t soff,
    int32_t sx,int32_t sy,int32_t dx,int32_t dy,int32_t width,int32_t height,
    struct b2l_blit_rect *r)
{
    if(!dw||!dh||!sw||!sh||dw>16384||dh>16384||sw>16384||sh>16384||
       ds<dw*4||ss<sw*4||ds>65536||ss>65536||sx<0||sy<0||dx<0||dy<0||
       (uint32_t)sx>=sw||(uint32_t)sy>=sh||(uint32_t)dx>=dw||(uint32_t)dy>=dh||
       width<=0||height<=0)return 0;
    uint32_t w=(uint32_t)width,h=(uint32_t)height;
    if(w>sw-(uint32_t)sx)w=sw-(uint32_t)sx;
    if(w>dw-(uint32_t)dx)w=dw-(uint32_t)dx;
    if(h>sh-(uint32_t)sy)h=sh-(uint32_t)sy;
    if(h>dh-(uint32_t)dy)h=dh-(uint32_t)dy;
    uint64_t end_s=(uint64_t)soff+((uint64_t)sy+h-1)*ss+((uint64_t)sx+w)*4;
    uint64_t end_d=((uint64_t)dy+h-1)*ds+((uint64_t)dx+w)*4;
    if(end_s>sbytes||end_d>dbytes)return 0;
    r->w=w;r->h=h;
    r->src=(uint64_t)soff+(uint64_t)sy*ss+(uint64_t)sx*4;
    r->dst=(uint64_t)dy*ds+(uint64_t)dx*4;
    return 1;
}

static inline int b2l_blit(void *dst,uint64_t dbytes,uint32_t dw,uint32_t dh,uint32_t ds,
    const void *src,uint64_t sbytes,uint32_t sw,uint32_t sh,uint32_t ss,uint32_t soff,
    int32_t sx,int32_t sy,int32_t dx,int32_t dy,int32_t width,int32_t height)
{
    struct b2l_blit_rect r;
    if(!dst||!src||!b2l_blit_clip(dbytes,dw,dh,ds,sbytes,sw,sh,ss,soff,sx,sy,dx,dy,width,height,&r))return 0;
    for(uint32_t y=0;y<r.h;++y)
        b2l_copy_row((uint8_t*)dst+r.dst+(uint64_t)y*ds,(const uint8_t*)src+r.src+(uint64_t)y*ss,(size_t)r.w*4);
    return 1;
}

/* Validate a source-rectangle to destination-rectangle scale without writing.
 * iOS Display Zoom presents a 1125x2436 surface into the 1440x2904 area, so the
 * copy path must resample rather than clip.  Both rectangles must fit their
 * buffers; no partial scaling is attempted. */
static inline int b2l_blit_scale_check(uint64_t dbytes,uint32_t dw,uint32_t dh,uint32_t ds,
    uint64_t sbytes,uint32_t sw,uint32_t sh,uint32_t ss,uint32_t soff,
    int32_t sx,int32_t sy,int32_t srw,int32_t srh,
    int32_t dx,int32_t dy,int32_t drw,int32_t drh)
{
    if(!dw||!dh||!sw||!sh||dw>16384||dh>16384||sw>16384||sh>16384||
       ds<dw*4||ss<sw*4||ds>65536||ss>65536)return 0;
    if(srw<=0||srh<=0||drw<=0||drh<=0||srw>(int32_t)sw||srh>(int32_t)sh||
       drw>(int32_t)dw||drh>(int32_t)dh)return 0;
    if(sx<0||sy<0||dx<0||dy<0||sx>(int32_t)(sw-srw)||sy>(int32_t)(sh-srh)||
       dx>(int32_t)(dw-drw)||dy>(int32_t)(dh-drh))return 0;
    uint64_t end_s=(uint64_t)soff+((uint64_t)(sy+srh-1))*ss+((uint64_t)(sx+srw))*4;
    uint64_t end_d=((uint64_t)(dy+drh-1))*ds+((uint64_t)(dx+drw))*4;
    if(end_s>sbytes||end_d>dbytes)return 0;
    return 1;
}

/* Nearest-neighbour scale.  Each destination row is assembled in a small
 * cached buffer and written with b2l_copy_row, so panel memory only sees
 * 8-byte-aligned wide stores plus a narrow tail.  Fixed-point stepping keeps
 * the inner loop free of divisions. */
static inline int b2l_blit_scale(void *dst,uint64_t dbytes,uint32_t dw,uint32_t dh,uint32_t ds,
    const void *src,uint64_t sbytes,uint32_t sw,uint32_t sh,uint32_t ss,uint32_t soff,
    int32_t sx,int32_t sy,int32_t srw,int32_t srh,
    int32_t dx,int32_t dy,int32_t drw,int32_t drh)
{
    if(!dst||!src||!b2l_blit_scale_check(dbytes,dw,dh,ds,sbytes,sw,sh,ss,soff,
        sx,sy,srw,srh,dx,dy,drw,drh))return 0;
    const uint64_t stepx=((uint64_t)srw<<16)/(uint32_t)drw;
    const uint64_t stepy=((uint64_t)srh<<16)/(uint32_t)drh;
    uint32_t buf[64];
    uint64_t fy=0;
    for(int32_t y=0;y<drh;++y,fy+=stepy){
        uint32_t syi=(uint32_t)(fy>>16);
        if(syi>=(uint32_t)srh)syi=(uint32_t)srh-1;
        const uint8_t *srow=(const uint8_t*)src+soff+((uint64_t)(sy+(int32_t)syi))*ss+
            ((uint64_t)sx)*4;
        uint8_t *drow=(uint8_t*)dst+((uint64_t)(dy+y))*ds+((uint64_t)dx)*4;
        uint64_t fx=0;
        for(int32_t x=0;x<drw;){
            uint32_t n=0;
            while(n<64&&x<drw){
                uint32_t sxi=(uint32_t)(fx>>16);
                if(sxi>=(uint32_t)srw)sxi=(uint32_t)srw-1;
                memcpy(&buf[n],srow+((uint64_t)sxi)*4,4);
                ++n;++x;fx+=stepx;
            }
            b2l_copy_row(drow+(uint64_t)(x-(int32_t)n)*4,buf,(size_t)n*4);
        }
    }
    return 1;
}

static inline uint64_t b2l_blit_load64(const uint8_t *p){uint64_t v;memcpy(&v,p,8);return v;}

#ifndef B2L_BLIT_SPAN_CHECK
#define B2L_BLIT_SPAN_CHECK(row,a,b,n) ((void)0)
#endif

/* Copy only what changed. shadow has the destination's layout and holds what
 * the destination currently shows; it lives in cached memory, while dst may be
 * uncached panel memory. Each row writes one span, from the first to the last
 * differing pixel, to both. *written receives the bytes written to dst.
 *
 * Spans are widened to 64-byte boundaries of the destination address (or the
 * row edges). On the S10+, short writes at arbitrary 4-byte offsets into the
 * write-combined panel memory silently stopped the whole machine at the first
 * changed frame (builds 0109-0118); 64-byte aligned spans (0119) do not.
 * Returns 1 when the rectangle was valid (even if nothing changed). */
static inline int b2l_blit_dirty(void *dst,void *shadow,uint64_t dbytes,uint32_t dw,uint32_t dh,uint32_t ds,
    const void *src,uint64_t sbytes,uint32_t sw,uint32_t sh,uint32_t ss,uint32_t soff,
    int32_t sx,int32_t sy,int32_t dx,int32_t dy,int32_t width,int32_t height,uint64_t *written)
{
    struct b2l_blit_rect r;
    *written=0;
    if(!dst||!shadow||!src||!b2l_blit_clip(dbytes,dw,dh,ds,sbytes,sw,sh,ss,soff,sx,sy,dx,dy,width,height,&r))return 0;
    size_t n=(size_t)r.w*4;
    for(uint32_t y=0;y<r.h;++y){
        const uint8_t *s=(const uint8_t*)src+r.src+(uint64_t)y*ss;
        uint8_t *m=(uint8_t*)shadow+r.dst+(uint64_t)y*ds;
        size_t a=0,b=n;
        while(a+8<=n&&b2l_blit_load64(s+a)==b2l_blit_load64(m+a))a+=8;
        while(a<n&&s[a]==m[a])a++;
        if(a==n)continue;
        while(b>=a+8&&b2l_blit_load64(s+b-8)==b2l_blit_load64(m+b-8))b-=8;
        while(b>a&&s[b-1]==m[b-1])b--;
        a&=~(size_t)3;b=(b+3)&~(size_t)3;          /* whole pixels */
        {
            uintptr_t row=(uintptr_t)dst+r.dst+(uint64_t)y*ds;
            size_t lo=(size_t)((row+a)&63),hi=(size_t)((64-((row+b)&63))&63);
            a=lo>a?0:a-lo;                         /* row is 4-byte aligned */
            b=b+hi>n?n:b+hi;
            B2L_BLIT_SPAN_CHECK(row,a,b,n);
        }
        memcpy(m+a,s+a,b-a);
        b2l_copy_row((uint8_t*)dst+r.dst+(uint64_t)y*ds+a,s+a,b-a);
        *written+=b-a;
    }
    return 1;
}
#endif
