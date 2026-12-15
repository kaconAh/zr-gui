# SPDX-License-Identifier: GPL-2.0-or-later
"""Add a small file to the root directory of a fresh exFAT volume."""
import struct


def add_root_file(stream,name,data):
    """Testing fork: add one small contiguous file to the root of a fresh exFAT volume.

    Allocates the first free clusters in the allocation bitmap, writes the data
    and a File/Stream/FileName entry set (NoFatChain) into the root directory.
    """
    stream.seek(0);boot=stream.read(512)
    heap,count,root=struct.unpack_from('<III',boot,88);bps=1<<boot[108];spc=1<<boot[109];cb=bps*spc
    def cl(c):return heap*bps+(c-2)*cb
    stream.seek(cl(root));rd=bytearray(stream.read(cb))
    bitmap=None
    for i in range(0,cb,32):
        if rd[i]==0x81:bitmap=struct.unpack_from('<IQ',rd,i+20)
    if not bitmap:raise ValueError('exFAT bitmap entry missing')
    stream.seek(cl(bitmap[0]));bm=bytearray(stream.read(bitmap[1]))
    need=max(1,(len(data)+cb-1)//cb);run=0;first=None
    for c in range(count):
        if bm[c//8]>>(c%8)&1:run=0;continue
        run+=1
        if run==need:first=c-need+1+2;break
    if first is None:raise ValueError('no free exFAT clusters')
    for c in range(first-2,first-2+need):bm[c//8]|=1<<(c%8)
    stream.seek(cl(bitmap[0]));stream.write(bm)
    stream.seek(cl(first));stream.write(data+bytes(need*cb-len(data)))
    up=name.upper().encode('utf-16-le');h=0
    for b in up:h=(((h>>1)|((h&1)<<15))+b)&0xffff
    units=name.encode('utf-16-le');n=len(name)
    names=(n+14)//15
    es=bytearray(32*(2+names))
    stamp=(46<<25)|(12<<21)|(7<<16)|(12<<11)  # 2026-12-07 12:00 DOS time
    es[0]=0x85;es[1]=1+names;struct.pack_into('<H',es,4,0x20);struct.pack_into('<III',es,8,stamp,stamp,stamp)
    es[32]=0xc0;es[33]=3;es[35]=n;struct.pack_into('<H',es,36,h)
    struct.pack_into('<Q',es,40,len(data));struct.pack_into('<IQ',es,52,first,len(data))
    for k in range(names):
        o=64+32*k;es[o]=0xc1;chunk=units[k*30:(k+1)*30];es[o+2:o+2+len(chunk)]=chunk
    cs=0
    for i,b in enumerate(es):
        if i in (2,3):continue
        cs=(((cs>>1)|((cs&1)<<15))+b)&0xffff
    struct.pack_into('<H',es,2,cs)
    for i in range(0,cb-len(es)+1,32):
        if all(rd[i+j]==0 for j in range(0,len(es),32)):
            rd[i:i+len(es)]=es;break
    else:raise ValueError('root directory full')
    stream.seek(cl(root));stream.write(rd)
