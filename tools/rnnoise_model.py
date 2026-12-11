#!/usr/bin/env python3
"""Turn RNNoise's published model into what the payload embeds (used by make_rnnoise_model.sh).

  rnnoise_model.py weights_blob.bin rnnoise_data.c outdir

- outdir/rnnoise_small.bin: the weight blob without the float copies of the
  layers that also have 8-bit weights. RNNoise uses the float copy when there
  is one, else the 8-bit one (which the model was trained for): same sound
  (about 56 dB apart), half the CPU and a quarter of the size.
- outdir/rnnoise_data.c: the model's setup code without the weight arrays
  (they come from the blob; build with -DUSE_WEIGHTS_FILE).
"""
import os
import struct
import sys

blob, data_c, outdir = sys.argv[1:4]

d = open(blob, 'rb').read()
entries, i = [], 0
while i < len(d):
    head, _ver, _typ, _size, block = struct.unpack_from('<4siiii', d, i)
    if head != b'DNNw':
        sys.exit('not an RNNoise weight blob')
    name = d[i + 20:i + 64].split(b'\0')[0].decode()
    entries.append((name, d[i:i + 64 + block]))
    i += 64 + block
names = {n for n, _ in entries}
keep = [(n, e) for n, e in entries if not (n.endswith('_weights_float') and n[:-len('float')] + 'int8' in names)]
out = b''.join(e for _, e in keep)
open(os.path.join(outdir, 'rnnoise_small.bin'), 'wb').write(out)
print('rnnoise_small.bin: %d of %d entries, %d bytes (was %d)' % (len(keep), len(entries), len(out), len(d)))

lines, skip = [], False
for line in open(data_c):
    if line.startswith('#ifndef USE_WEIGHTS_FILE'):
        skip = True
        continue
    if skip:
        if line.startswith('#endif /* USE_WEIGHTS_FILE */'):
            skip = False
        continue
    lines.append(line)
open(os.path.join(outdir, 'rnnoise_data.c'), 'w').write(''.join(lines))
print('rnnoise_data.c: setup code only')
