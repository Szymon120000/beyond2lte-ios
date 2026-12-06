#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause
"""Compile the actual B2LBlit.h scaler and check Display Zoom resampling.

iOS Display Zoom presents a 1125x2436 surface (bpr 4608) into the 1440x2904
area below the camera band (row 5760).  A straight copy clipped that to
1125x2436 and its 4500-byte rows faulted the kernel; the scale path writes
full 5760-byte rows through b2l_copy_row.
"""
import pathlib, subprocess, tempfile
ROOT = pathlib.Path(__file__).resolve().parents[1]
PROGRAM = r'''
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "B2LBlit.h"
static uint32_t px(const uint8_t *p,uint32_t stride,uint32_t x,uint32_t y){
    uint32_t v;memcpy(&v,p+(size_t)y*stride+(size_t)x*4,4);return v;
}
int main(void){
    const uint32_t sw=1125,sh=2436,ss=4608,dw=1440,dh=2904,ds=5760;
    uint8_t *src=malloc((size_t)ss*sh),*dst=malloc((size_t)ds*dh);
    uint8_t *shadow=malloc((size_t)ds*dh);
    if(!src||!dst||!shadow)return 2;
    for(uint32_t y=0;y<sh;++y)for(uint32_t x=0;x<sw;++x){
        uint32_t v=0xff000000u|((y&0xff)<<8)|(x&0xff);
        memcpy(src+(size_t)y*ss+(size_t)x*4,&v,4);
    }
    memset(dst,0,(size_t)ds*dh);memset(shadow,0,(size_t)ds*dh);
    if(!b2l_blit_scale(dst,(uint64_t)ds*dh,dw,dh,ds,src,(uint64_t)ss*sh,sw,sh,ss,0,
                       0,0,sw,sh,0,0,dw,dh))return 3;
    if(px(dst,ds,0,0)!=px(src,ss,0,0))return 4;
    if(px(dst,ds,dw-1,0)!=px(src,ss,sw-1,0))return 5;
    if(px(dst,ds,0,dh-1)!=px(src,ss,0,sh-1))return 6;
    if(px(dst,ds,dw-1,dh-1)!=px(src,ss,sw-1,sh-1))return 7;
    for(uint32_t y=0;y<dh;y+=97)for(uint32_t x=0;x<dw;x+=89){
        uint32_t ex=(uint32_t)(((uint64_t)x*sw)/dw),ey=(uint32_t)(((uint64_t)y*sh)/dh);
        if(px(dst,ds,x,y)!=px(src,ss,ex,ey))return 8;
    }
    if(!b2l_blit_scale(shadow,(uint64_t)ds*dh,dw,dh,ds,src,(uint64_t)ss*sh,sw,sh,ss,0,
                       0,0,sw,sh,0,0,dw,dh))return 9;
    if(memcmp(dst,shadow,(size_t)ds*dh))return 10;
    memset(dst,0,(size_t)ds*dh);
    if(!b2l_blit_scale(dst,(uint64_t)ds*dh,dw,dh,ds,src,(uint64_t)ss*sh,sw,sh,ss,0,
                       10,20,100,200,30,40,400,800))return 11;
    if(px(dst,ds,30,40)!=px(src,ss,10,20))return 12;
    if(px(dst,ds,29,40)!=0||px(dst,ds,30,39)!=0||px(dst,ds,430,40)!=0)return 13;
    if(b2l_blit_scale(dst,(uint64_t)ds*dh,dw,dh,ds,src,(uint64_t)ss*sh,sw,sh,ss,0,
                      0,0,sw+1,sh,0,0,dw,dh))return 14;
    if(b2l_blit_scale(dst,(uint64_t)ds*dh,dw,dh,ds,src,(uint64_t)ss*sh,sw,sh,ss,0,
                      0,0,sw,sh,0,0,dw+1,dh))return 15;
    puts("Blit scale: 1125x2436 -> 1440x2904, sub-rect, rejects PASS");
    return 0;
}
'''
with tempfile.TemporaryDirectory() as td:
    d = pathlib.Path(td)
    (d / 't.c').write_text(PROGRAM)
    subprocess.run(['clang', '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,alignment,undefined', '-fno-sanitize-recover=all',
                    '-I', str(ROOT / 'xnu-overlay/iokit/Kernel/arm'),
                    str(d / 't.c'), '-o', str(d / 't')], check=True)
    subprocess.run([str(d / 't')], check=True)
