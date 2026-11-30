#!/usr/bin/env python3
# Replay a received-RTP dump (luneos-imsd with IMSD_RX_DUMP=file) to 127.0.0.1:port with its
# original arrival timing, into media-loop (MEDIA_LOOP_SECS=n), to repeat a real call's far end:
#   rx-replay.py dump port [seconds to skip]
import sys, struct, socket, time
d = open(sys.argv[1], 'rb').read(); port = int(sys.argv[2]); skip = float(sys.argv[3]) if len(sys.argv) > 3 else 0
i = 0; pk = []
while i + 10 <= len(d):
    t, n = struct.unpack_from('<QH', d, i); i += 10; pk.append((t, d[i:i+n])); i += n
t0 = pk[0][0] + int(skip * 1e6); pk = [x for x in pk if x[0] >= t0]
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); start = time.monotonic()
for t, p in pk:
    w = start + (t - t0) / 1e6 - time.monotonic()
    if w > 0: time.sleep(w)
    s.sendto(p, ("127.0.0.1", port))
