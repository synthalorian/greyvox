#!/usr/bin/env bash
# Live path on a private fake microphone. Never opens a real one: it checks the link before recording.
cd "$(dirname "$0")"; pactl list short sources | grep -q greyvox_mic && { echo "Greyvox is running. Stop it first: greyvox stop"; exit 1; }
T=$(mktemp -d); export GREYVOX_SOCKET=$T/s
M=$(pactl load-module module-null-sink sink_name=gvtest sink_properties=device.description=gvtest)
./greyvox-engine --mic=gvtest.monitor --apps=gvnone denoise=0 gate_db=-90 & E=$!
trap 'kill $E $R 2>/dev/null; pactl unload-module $M; rm -rf $T' EXIT
sleep 1
links=$(pw-link -l | grep -A1 '^greyvox_input:' | grep '|<-'); echo "$links"
if [ -z "$links" ] || grep -qv gvtest <<<"$links"; then echo "NOT on the fake microphone, stopping"; exit 1; fi
q(){ python3 - "$1" <<<'import os,socket,sys
s=socket.socket(socket.AF_UNIX); s.connect(os.environ["GREYVOX_SOCKET"]); s.sendall(sys.argv[1].encode()+b"\n"); print(s.makefile().readline()[:150])'; }
parec -d greyvox_mic --format=float32le --rate=48000 --channels=1 --latency-msec=20 > $T/rec & R=$!
sleep 1
A=/usr/share/sounds/alsa/Front_Center.wav
paplay -d gvtest $A; sleep .3; q "load orc pitch=-5 formant=0.76"; paplay -d gvtest $A; sleep .5; q "set nonsense 3"; q status
kill $R
python3 - $T/rec <<'P'
import sys, numpy as np
x=np.fromfile(sys.argv[1],np.float32); f=4096; prev=None; h=[]
for i in range(0,len(x)-f,1024):
    s=x[i:i+f]
    if np.sqrt(np.mean(s**2))<.02: continue
    s=(s-s.mean())*np.hanning(f); c=np.fft.irfft(abs(np.fft.rfft(s,2*f))**2); c/=c[0]; k=np.argmax(c[80:900])+80
    if c[k]>.5: h.append((i/48000,48000/k))
t=np.array(h); gap=np.argmax(np.diff(t[:,0]))+1 if len(t)>2 else 0
a,b=np.median(t[:gap,1]),np.median(t[gap:,1]); d=12*np.log2(b/a)
print(f"recorded {len(x)/48000:.1f}s peak {abs(x).max():.2f}; clean {a:.0f} Hz, orc {b:.0f} Hz = {d:+.1f} semitones"); sys.exit(int(abs(d+5)>1.2))
P
