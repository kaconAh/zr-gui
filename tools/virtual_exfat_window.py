# SPDX-License-Identifier: GPL-2.0-or-later
"""Locate the exFAT volume in a card image."""
from pathlib import Path
import struct


def window(path):
    path=Path(path)
    if not path.is_file():raise ValueError('Regular virtual card/volume file required')
    size=path.stat().st_size
    with path.open('rb') as source:
        boot=source.read(512)
        if len(boot)!=512:raise ValueError('Short volume header')
        if boot[3:11]==b'EXFAT   ':return 0,size
        if boot[510:]!=b'\x55\xaa':raise ValueError('No exFAT volume or MBR')
        entries=[boot[446+k*16:462+k*16] for k in range(4)]
        present=[entry for entry in entries if any(entry)]
        if len(present)!=1 or present[0][4]!=7:raise ValueError('Exactly one generated exFAT partition required')
        start,sectors=struct.unpack_from('<II',present[0],8)
        offset,length=start*512,sectors*512
        if offset<512 or length<512 or offset+length>size:raise ValueError('Partition exceeds regular card')
        source.seek(offset);boot=source.read(512)
        if boot[3:11]!=b'EXFAT   ':raise ValueError('Partition is not exFAT')
    return offset,length


