#!/usr/bin/env python3
"""Offline checks on real speech. --level writes loudness trims back to presets.json."""
import json, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import numpy as np
D = Path(__file__).resolve().parent; SR = 48000
def load(f):
    r = subprocess.run(["ffmpeg","-v","error","-i",f,"-f","f32le","-ac","1","-ar",str(SR),"-"],capture_output=True,check=True).stdout
    return np.frombuffer(r, np.float32)
A = "/usr/share/sounds/alsa/"
gap = np.zeros(SR//3, np.float32)
speech = np.concatenate([np.concatenate([load(A+n+".wav"), gap]) for n in ("Front_Center","Rear_Left","Side_Right","Front_Left","Rear_Center")])
speech = speech*(0.35/np.abs(speech).max())
def run(x, p):
    t = time.perf_counter()
    o = subprocess.run([str(D/"greyvox-engine"),"--offline",*[f"{k}={v}" for k,v in p.items()]],input=x.astype(np.float32).tobytes(),capture_output=True,check=True).stdout
    return np.frombuffer(o, np.float32), time.perf_counter()-t
def loud(x):                                   # speech-weighted level of the voiced parts
    f = np.fft.rfft(x); q = np.fft.rfftfreq(len(x),1/SR); w = 1/np.sqrt(1+(180/np.maximum(q,1))**4)/np.sqrt(1+(q/7000)**4)
    y = np.fft.irfft(f*w,len(x)); r = np.sqrt([np.mean(b**2) for b in np.array_split(y,len(y)//2400)])
    return 20*np.log10(np.sqrt(np.mean(r[r>r.max()*.1]**2))+1e-9)
def f0(x):
    out=[]
    for i in range(0,len(x)-4096,2048):
        s=x[i:i+4096]; 
        if np.sqrt(np.mean(s**2))<.02: continue
        s=(s-s.mean())*np.hanning(4096); c=np.fft.irfft(np.abs(np.fft.rfft(s,8192))**2); c/=c[0]
        k=np.argmax(c[80:900])+80
        if c[k]>.45: out.append(SR/k)
    return np.median(out) if out else 0
male,_ = run(speech,{"denoise":0,"gate_db":-90,"pitch":-8,"formant":.85})   # the same speaker, turned into a low voice
P = json.loads((D/"presets.json").read_text()); base = {"denoise":0,"gate_db":-90}
ref,_ = run(speech,base); target = loud(ref); bad = 0
def src(v): return male if "target_hz" in v["p"] else speech
if "--level" in sys.argv:
    def trim(v):
        for _ in range(2):
            o,_t = run(src(v),{**base,**v["p"]}); v["p"]["gain_db"]=round(float(np.clip(v["p"].get("gain_db",0)+target-loud(o),-20,20)),1)
    with ThreadPoolExecutor(3) as ex: list(ex.map(trim,[v for k,v in P.items() if k!="clean"]))
    (D/"presets.json").write_text("{\n"+",\n".join(f'  {json.dumps(k)}: {json.dumps(v,ensure_ascii=False)}' for k,v in P.items())+"\n}\n")
print(f"speech {len(speech)/SR:.1f}s  f0 {f0(speech):.0f} Hz  clean level {target:.1f} dB")
for n in (-12,-5,5,12):
    o,_ = run(speech,{**base,"pitch":n}); got=12*np.log2(f0(o)/f0(speech)); ok=abs(got-n)<.7; bad+=not ok
    print(f"pitch {n:+d} -> {got:+.1f} {'ok' if ok else 'BAD'}")
click = np.zeros(SR,np.float32); t=np.arange(960); click[SR//2:SR//2+960]=.3*np.sin(TAU:=2*np.pi*400*t/SR)*np.hanning(960)
for name,p in (("clean",{**base}),("clean+denoise",{**base,"denoise":1}),("shifted",{**base,"pitch":-5,"formant":.8})):
    o,_=run(click,p); e=np.convolve(o**2,np.ones(480),"same"); print(f"delay {name}: {(np.argmax(e)-SR//2-480)/48:.0f} ms (engine only)")
noise = np.random.default_rng(1).normal(0,.01,len(speech)).astype(np.float32)
o,_=run(noise,{"gate_db":-90}); print(f"denoise: hiss {20*np.log10(np.std(noise)):.0f} -> {20*np.log10(np.std(o[SR:])+1e-9):.0f} dB")
Path(D/"samples").mkdir(exist_ok=True)
def check(kv):
    k,v=kv; o,t=run(src(v),{**base,**v["p"]}); s,_=run(np.zeros(SR*8,np.float32),v["p"])
    subprocess.run(["ffmpeg","-v","error","-y","-f","f32le","-ar",str(SR),"-ac","1","-i","-",str(D/"samples"/f"{k}.wav")],input=o.tobytes(),check=True)
    pk=np.abs(o).max(); l=loud(o); tail=np.abs(s[-SR:]).max()
    ok=np.isfinite(o).all() and pk<=.901 and abs(l-target)<2.5 and tail<1e-3
    return ok, f"{k:9} level {l-target:+5.1f} dB  peak {pk:.2f}  cpu {100*t/(len(speech)/SR):4.1f}%  silence {tail:.0e} {'ok' if ok else 'BAD'}"
with ThreadPoolExecutor(3) as ex:                # three at a time: quick, and leaves a running game alone
    for ok,line in ex.map(check,P.items()): bad+=not ok; print(line)
def ltas(x):                                    # long-term spectrum in third octaves, level removed
    s=np.mean([np.abs(np.fft.rfft(x[i:i+4096]*np.hanning(4096)))**2 for i in range(0,len(x)-4096,2048)],0); q=np.fft.rfftfreq(4096,1/SR)
    b=np.array([10*np.log10(s[(q>=f/1.12)&(q<f*1.12)].mean()+1e-12) for f in 250*2**(np.arange(15)/3)]); return b-b.mean()
real=ltas(speech); before=np.abs(ltas(male)-real).mean(); print(f"low test voice {f0(male[SR*2:]):.0f} Hz, timbre {before:.1f} dB from the real woman")
def woman(kv):
    k,v=kv; r=[]; good=True
    for n,x in (("low",male),("high",speech)):
        o,_=run(np.concatenate([x,x]),{**base,**v["p"]}); o=o[len(x):]; e=12*np.log2(f0(o)/v["p"]["target_hz"]); good&=abs(e)<1.5; r.append(f"{n} speaker {e:+.1f} st")
        if n=="low": d=np.abs(ltas(o)-real).mean(); good&=d<before; r.append(f"timbre {d:.1f} dB")
    return good,f"{k:14} "+", ".join(r)+(" ok" if good else " BAD")
with ThreadPoolExecutor(3) as ex:
    for ok,line in ex.map(woman,[i for i in P.items() if "target_hz" in i[1]["p"]]): bad+=not ok; print(line)
sys.exit(bool(bad))
