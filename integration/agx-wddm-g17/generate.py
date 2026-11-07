#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Encode sparse initialization words from public Rust output, not firmware."""
import argparse,hashlib,pathlib,struct

def render(directory):
    root=pathlib.Path(directory)
    out=['/* SPDX-License-Identifier: MIT */',
         '/* Generated public initialization DATA, not firmware machine code.',
         ' * Linux e50ba38b, m5/initdata.rs (GPL-2.0-only OR MIT, MIT option).',
         ' * Reproduce with integration/agx-wddm-g17/reference.rs and generate.py.',
         ' * Do not edit. Full-buffer differential validation uses unchanged Rust. */']
    layouts=[]
    protection=[0,0,1,2,0,0,1,1,1,1,2,2,2,2,2]
    for line in (root/'objects.txt').read_text().splitlines():
        i,va,size=line.split();i=int(i);layouts.append((int(va,16),int(size,16),protection[i]))
    out+=['static const struct agxw_g17_object_info g17_objects[] = {']
    out += [f'    {{UINT64_C(0x{va:x}), 0x{size:x}u, {p}u}},' for va,size,p in layouts]
    out+=['};','struct g17_word_run { uint32_t object, offset, count, value; };',
          'static const struct g17_word_run g17_words[] = {']
    for i,(_,size,_) in enumerate(layouts):
        data=(root/f'object-{i:02}.bin').read_bytes();assert len(data)==size
        if i==3:assert data[0xb75c:0xb764]==bytes(8)
        words=struct.unpack('<'+str(size//4)+'I',data);n=0
        while n<len(words):
            if not words[n]:n+=1;continue
            end=n+1
            while end<len(words) and words[end]==words[n]:end+=1
            out.append(f'    {{{i}u, 0x{n*4:x}u, {end-n}u, UINT32_C(0x{words[n]:08x})}},')
            n=end
    out+=['};','struct g17_mapping { uint64_t va, physical; uint32_t object, pages, protection; };',
          'static const struct g17_mapping g17_mappings[] = {']
    for i,(va,size,p) in enumerate(layouts):out.append(f'    {{UINT64_C(0x{va:x}), 0, {i}u, {size//0x4000}u, {p}u}},')
    for line in (root/'aliases.txt').read_text().splitlines():
        i,va=line.split();i=int(i);out.append(f'    {{UINT64_C(0x{int(va,16):x}), 0, {i}u, {layouts[i][1]//0x4000}u, 3u}},')
    for line in (root/'mmio.txt').read_text().splitlines():
        pa,va,size,flag=line.split();out.append(f'    {{UINT64_C(0x{int(va,16):x}), UINT64_C(0x{int(pa,16):x}), UINT32_MAX, {int(size,16)//0x4000}u, {4 if int(flag)==0 else 5}u}},')
    out+=['};','']
    return '\n'.join(out)
if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('reference');p.add_argument('output');a=p.parse_args()
    pathlib.Path(a.output).write_text(render(a.reference))
