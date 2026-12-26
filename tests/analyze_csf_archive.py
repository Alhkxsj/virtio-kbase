"""Offline: summarize saved MTK dmesg dumps, never emit addresses or commands."""
import collections
import re
import sys
import tarfile

hexline = re.compile(rb'^\[\s*[\d.]+\] ((?:[a-f0-9]{16} ){7}[a-f0-9]{16})$')
templates = {}
for path in sorted(sys.argv[1:]):
    with tarfile.open(path) as t:
        log = t.extractfile(next(e for e in t if e.name.endswith('/dmesg.txt')))
        rows = [m[1] for line in log if (m := hexline.match(line))]
    if not rows:
        continue
    # Derive the minimum period without assuming a ring size.
    prefix = [0] * len(rows)
    for i in range(1, len(rows)):
        j = prefix[i-1]
        while j and rows[i] != rows[j]:
            j = prefix[j-1]
        prefix[i] = j + (rows[i] == rows[j])
    period = len(rows) - prefix[-1]
    print(path.split('@')[-1], 'lines', len(rows), 'period', period)
    if period * 2 > len(rows):
        print('no full repeat')
        for stamp, known in templates.items():
            print('rows also seen at',stamp,sum(x in known for x in rows),'of',len(rows))
        continue
    templates[path.split('@')[-1]] = set(rows[:period])
    words = b' '.join(rows[:period]).split()
    # Rotate after the largest unused gap. This is a candidate boundary,
    # not a measurement of the hardware INSERT or EXTRACT registers.
    live = [i for i,x in enumerate(words) if int(x,16)]
    if not live:
        continue
    gap, start = max((b-a-1,b%len(words)) for a,b in zip(live,live[1:]+[live[0]+len(words)]))
    used = len(words)-gap
    ring = (words[start:]+words[:start])[:used]
    begin = [i for i,x in enumerate(ring) if x == ring[0]]
    sizes = collections.Counter((b-a)*8 for a,b in zip(begin, begin[1:]+[used]))
    print('ring_bytes',period*64,'start_mod64',start*8%64,'end_mod64',(start+used)*8%64,
          'occupied_bytes',used*8,'candidate_packet_sizes',dict(sizes))
