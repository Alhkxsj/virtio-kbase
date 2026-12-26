"""Decode only the archived 08:25:50 instance. Emit no GPU addresses."""
from collections import Counter
from pathlib import Path
from sys import argv

rows = [row.split("] ")[1] for row in Path(argv[1]).read_text().splitlines()]
assert len(rows) >= 2048 and rows[:1024] == rows[1024:2048]
words = [int(x, 16) for row in rows[:1024] for x in row.split()]
assert len(words) == 8192
live = [i for i, value in enumerate(words) if value]
gap, start = max((b-a-1, b % len(words))
                 for a,b in zip(live,live[1:]+[live[0]+len(words)]))
r = (words[start:] + words[:start])[:len(words)-gap]
idx = [i for i,x in enumerate(r) if x == r[0]] + [len(r)]
packets = [r[i:j] for i,j in zip(idx,idx[1:])]
assert len(packets) == 277 and len(r)*8 == 46344
assert all(p[5] == (34 << 56) | 12 and p[-2] >> 56 == 51 for p in packets)
assert all(len({p[i] for p in packets}) == 1 for i in [6,7,-4])
calls = []
for j,p in enumerate(packets):
    for i,op in enumerate(p):
        if op >> 56 == 32:
            assert i >= 2 and p[i-2] >> 48 == 0x17c and p[i-1] >> 48 == 0x27e
            va, size = p[i-2] & ((1<<48)-1), p[i-1] & 0xffffffff
            assert va and not va % 4096 and size and not size % 8
            calls.append((j,va,size))
assert len(calls) == 361
print('08:25:50 | 1024 rows x 64 bytes, two exact periods')
print('packet bytes -> count:', dict(Counter(len(p)*8 for p in packets)))
print('VERTEX_TILER REQ_RESOURCE=0xc:',len(packets))
print('outer SYNC_WAIT32/64:',sum(x >> 56 in (39,53) for x in r))
print('CALLs:',len(calls),'unique destinations:',len(set(va for _,va,_ in calls)))
print('CALL bytes 160:',sum(n==160 for _,_,n in calls),'over 4096:',sum(n>4096 for _,_,n in calls),'max:',max(n for _,_,n in calls))
print('same final flush ID:',[i for i,p in enumerate(packets) if p[9]==packets[-1][9]])
for j,va,n in calls[-4:]:
    prior = [k for k,b,_ in calls if va==b and k<j]
    print('packet',j,'bytes',[idx[j]*8,idx[j+1]*8],'CALL offset',(idx[j]+next(i for i,x in enumerate(packets[j]) if x>>56==32))*8,'len',n,'prior uses',len(prior),'last',max(prior))
# A conditional reconstruction, not an observed fault address or program counter.
insert = len(r)*8
possible = []
for extract in range(0,insert,8):
    begin = max(0,extract//64*64 - 256)
    end = min(begin+512,insert)
    if (end-begin)%64:
        possible.append(extract)
assert possible == list(range(46144,46344,8))
print('assuming a first lap, INSERT=46344 and EXTRACT<INSERT, possible EXTRACT:',min(possible),max(possible),'step 8')

slots = sorted({v for _,v,_ in calls})
assert min(b-a for a,b in zip(slots,slots[1:])) >= 65536
assert all(size <= 65536 for _,_,size in calls)
assert all((p[-3] & ((1<<48)-1)) == 1 and p[-1] >> 56 == 47 for p in packets)
print('distinct CALL bases: minimum spacing 64 KiB; no inter-base overlap')
print('53 hypothetical 64 KiB slots span', (slots[-1]+65536-slots[0])//1024, 'KiB')
print('all 277 packets end with a unit SYNC_ADD64 and ERROR_BARRIER')
if len(argv) == 3 and argv[2] == '--check-parser':
    import subprocess, struct, tempfile
    root = Path(__file__).resolve().parent.parent
    mesa = root.parent / 'mesa-virtio'
    build = mesa/'build-virtio/src'
    with tempfile.TemporaryDirectory() as d:
        out = Path(d)/'test_stream_refs'
        args = ['cc','-O2','-Wall','-Wextra','-ffunction-sections','-fdata-sections',
                '-fsanitize=undefined','-fno-sanitize-recover=all','-Wl,--gc-sections',
                '-I'+str(root/'include'),'-I'+str(root/'src'),
                '-I'+str(mesa/'include'),'-I'+str(mesa/'src/panfrost/vulkan'),
                root/'tests/test_stream_refs.c',
                *sorted(build.glob('panfrost/vulkan/libpanvk_v*.a.p/panvk_vX_kbase_csf_encode.c.o')),
                build/'util/libmesa_util.a', build/'c11/impl/libmesa_util_c11.a','-pthread','-lm','-o',out]
        subprocess.run(args,check=True)
        symbols = subprocess.check_output(['nm','-u',out],text=True)
        assert not any(' '+x+'@' in symbols for x in ('ioctl','open','open64','mmap'))
        raw = struct.pack('<53Q',*slots) + b''.join(struct.pack('<I%dQ'%len(p),len(p),*p) for p in packets)
        subprocess.run([out],input=raw,check=True,timeout=10)
