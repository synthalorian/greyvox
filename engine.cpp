// Greyvox engine: microphone -> character voice -> virtual microphone, on PipeWire.
// SPDX-License-Identifier: GPL-2.0-or-later
#include <pipewire/pipewire.h>
#include <pipewire/extensions/metadata.h>
#include <spa/param/audio/format-utils.h>
#include <rubberband/RubberBandLiveShifter.h>
#include <rnnoise.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <poll.h>
#include <unistd.h>
#include <xmmintrin.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <mutex>

static constexpr int SR = 48000;
static constexpr float TAU = 6.283185307f;
static float db(float d) { return std::pow(10.f, d / 20.f); }

// ---------------------------------------------------------------- parameters
enum P { ON, DENOISE, GATE, TARGET, BREATH, PITCH, FORMANT, L_PITCH, L_FORMANT, L_MIX, RING_HZ, RING, GROWL_HZ, GROWL,
         VOC_HZ, VOC_NOISE, VOC, DRIVE, LOW, HIGH, LOWPASS, HIGHPASS, CHORUS, COMB_MS, COMB_FB, COMB,
         ECHO_MS, ECHO_FB, ECHO, VERB_SIZE, VERB, GAIN, NPARAM };
struct Def { const char *name; float lo, hi, def; bool global; };
static const Def DEFS[NPARAM] = {
  {"on",0,1,1,true}, {"denoise",0,1,1,true}, {"gate_db",-90,-20,-55,true},
  {"target_hz",0,400,0,false}, {"breath",0,1,0,false},
  {"pitch",-14,14,0,false}, {"formant",.5f,1.8f,1,false},
  {"layer_pitch",-24,14,0,false}, {"layer_formant",.5f,1.8f,1,false}, {"layer_mix",0,1,0,false},
  {"ring_hz",5,1500,50,false}, {"ring_mix",0,1,0,false}, {"growl_hz",10,120,45,false}, {"growl",0,1,0,false},
  {"voc_hz",40,400,100,false}, {"voc_noise",0,1,1,false}, {"voc_mix",0,1,0,false},
  {"drive",0,1,0,false}, {"low_db",-18,18,0,false}, {"high_db",-18,18,0,false},
  {"lowpass",500,20000,20000,false}, {"highpass",60,2000,80,false},
  {"chorus",0,1,0,false}, {"comb_ms",.5f,30,6,false}, {"comb_fb",0,.9f,.6f,false}, {"comb_mix",0,1,0,false},
  {"echo_ms",40,900,300,false}, {"echo_fb",0,.8f,.35f,false}, {"echo_mix",0,1,0,false},
  {"verb_size",0,1,.5f,false}, {"verb_mix",0,1,0,false}, {"gain_db",-24,24,0,false},
};
static std::atomic<float> g_par[NPARAM];
static std::atomic<float> g_in{0}, g_out{0};
static std::atomic<unsigned> g_underruns{0};

static bool set_param(const std::string &k, const std::string &v) {
  char *end = nullptr;
  float f = std::strtof(v.c_str(), &end);
  if (end == v.c_str() || *end || !std::isfinite(f)) return false;
  for (int i = 0; i < NPARAM; i++)
    if (k == DEFS[i].name) { g_par[i] = std::clamp(f, DEFS[i].lo, DEFS[i].hi); return true; }
  return false;
}

// ---------------------------------------------------------------- DSP parts
struct Biquad {
  float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
  float run(float x) { float y = b0*x + z1; z1 = b1*x - a1*y + z2; z2 = b2*x - a2*y; return y; }
  void norm(float a0) { b0/=a0; b1/=a0; b2/=a0; a1/=a0; a2/=a0; }
  void pass(float f, bool high) {
    float w = TAU*std::min(f, SR*.45f)/SR, c = cosf(w), al = sinf(w)/(2*.7071f);
    b1 = high ? -(1+c) : 1-c; b0 = b2 = high ? (1+c)/2 : (1-c)/2; a1 = -2*c; a2 = 1-al; norm(1+al);
  }
  void band(float f, float q) {
    float w = TAU*f/SR, al = sinf(w)/(2*q);
    b0 = al; b1 = 0; b2 = -al; a1 = -2*cosf(w); a2 = 1-al; norm(1+al);
  }
  void shelf(float f, float gdb, bool high) {
    float A = powf(10, gdb/40), w = TAU*f/SR, c = cosf(w), s = high ? -1.f : 1.f;
    float r = 2*sqrtf(A)*sinf(w)*.7071f;
    b0 = A*((A+1) - s*(A-1)*c + r); b1 = s*2*A*((A-1) - s*(A+1)*c); b2 = A*((A+1) - s*(A-1)*c - r);
    a1 = -s*2*((A-1) + s*(A+1)*c); a2 = (A+1) + s*(A-1)*c - r;
    norm((A+1) + s*(A-1)*c + r);
  }
};
struct Delay {
  std::vector<float> b; int w = 0;
  explicit Delay(int n) : b(n, 0.f) {}
  void put(float x) { b[w] = x; if (++w == (int)b.size()) w = 0; }
  float get(float d) const {                       // d samples ago, d >= 1
    float p = w - d; if (p < 0) p += b.size();
    int i = (int)p; float f = p - i; int j = i + 1 == (int)b.size() ? 0 : i + 1;
    return b[i]*(1-f) + b[j]*f;
  }
};
struct Shifter {                                    // pitch and throat size, moved separately
  static constexpr int N = 512;
  RubberBand::RubberBandLiveShifter s{SR, 1, RubberBand::RubberBandLiveShifter::OptionFormantPreserved};
  bool live = false;
  void run(const float *in, float *out, float semis, float formant) {
    if (!live) { s.reset(); live = true; }
    s.setPitchScale(pow(2.0, semis/12.0));
    s.setFormantScale(formant);
    const float *i[1] = {in}; float *o[1] = {out};
    s.shift(i, o);
  }
};
struct Tracker {                                    // learns how high the speaker's own voice is
  static constexpr int W = 480, L0 = 28, L1 = 172;  // 12 kHz: 40 ms window, 70 to 430 Hz
  float b[W+L1] = {}, last[48] = {}, hz = 0; Biquad lp; float acc = 0; int dec = 0, n = 0;
  Tracker() { lp.pass(900, false); }
  void feed(const float *x, int c) {
    float d[256]; int k = 0;
    for (int i = 0; i < c; i++) { acc = lp.run(x[i]); if (++dec == 4) { dec = 0; d[k++] = acc; } }
    memmove(b, b+k, (W+L1-k)*4); memcpy(b+W+L1-k, d, k*4);
    const float *s = b+L1; float e = 1e-9f; for (int i = 0; i < W; i++) e += s[i]*s[i];
    if (e/W < 1e-5f) return;                        // quieter than speech
    float r[L1+1], best = 0;
    for (int l = L0-1; l <= L1; l++) { float c2 = 0, e2 = 1e-9f; for (int i = 0; i < W; i++) { c2 += s[i]*s[i-l]; e2 += s[i-l]*s[i-l]; } r[l] = c2/sqrtf(e*e2); if (l >= L0) best = std::max(best, r[l]); }
    if (best < .75f) return;                        // not a sung-out vowel
    int l = L0; while (l < L1 && !(r[l] > .9f*best && r[l] >= r[l-1] && r[l] >= r[l+1])) l++;
    if (l >= L1) return;
    last[n++ % 48] = log2f(12000.f/l); if (n < 24) return;
    float t[48]; int m = std::min(n, 48); std::copy(last, last+m, t); std::nth_element(t, t+m/2, t+m);
    float now = t[m/2], cur = hz > 0 ? log2f(hz) : now;
    hz = exp2f(cur + (now-cur)*(n < 200 ? .05f : .002f));  // quick at first, then slow, so your own rise and fall survives
  }
};
struct Vocoder {                                    // rebuilds speech from hiss and/or a buzzing tone
  static constexpr int B = 20;
  Biquad an[B][2], sy[B][2]; float env[B] = {}, ph = 0;
  Vocoder() {
    for (int i = 0; i < B; i++) {
      float f = 130.f*powf(8500.f/130.f, i/(B-1.f));
      for (int k = 0; k < 2; k++) { an[i][k].band(f, 4.2f); sy[i][k].band(f, 4.2f); }
    }
  }
  float run(float x, float hz, float noise, float rnd) {
    ph += hz/SR; if (ph >= 1) ph -= 1;
    float car = (2*ph-1)*(1-noise)*1.6f + rnd*noise, y = 0;
    for (int i = 0; i < B; i++) {
      float a = fabsf(an[i][1].run(an[i][0].run(x)));
      env[i] += (a - env[i])*(a > env[i] ? .012f : .0025f);
      y += sy[i][1].run(sy[i][0].run(car))*env[i];
    }
    return y*14.f;
  }
};
struct Reverb {                                     // Schroeder/Moorer room
  static constexpr int C[8] = {1214,1293,1390,1476,1548,1623,1695,1760}, A[4] = {605,480,371,245};
  std::vector<Delay> c, a; float lp[8] = {};
  Reverb() { for (int n : C) c.emplace_back(n+2); for (int n : A) a.emplace_back(n+2); }
  float run(float x, float size) {
    float fb = .72f + .25f*size, y = 0;
    for (int i = 0; i < 8; i++) {
      float d = c[i].get(C[i]); lp[i] += (d - lp[i])*.7f; c[i].put(x*.03f + lp[i]*fb); y += d;
    }
    for (int i = 0; i < 4; i++) { float d = a[i].get(A[i]), v = y + d*.5f; a[i].put(v); y = d - v*.5f; }
    return y*3.f;
  }
};

struct Chain {
  static constexpr int N = Shifter::N;
  Shifter s1, s2; Tracker trk; Vocoder voc; Reverb verb;
  Delay cho{4800}, comb{4800}, echo{SR+8};
  Biquad hp0, hp, lp, lo, hi, dc, air; float br = 0;
  float sm[NPARAM], gate = 0, comp = 0, lim = 1, p_ring = 0, p_gr = 0, p_gr2 = 0, p_ch = 0, rasp = 0, wet = 1;
  uint32_t seed = 0x9E3779B9;
  float t1[N], t2[N], dry[N];
  Chain() {
    for (int i = 0; i < NPARAM; i++) sm[i] = g_par[i];
    hp0.pass(75, true); dc.pass(35, true); air.pass(2500, true);
  }
  float rnd() { seed ^= seed<<13; seed ^= seed>>17; seed ^= seed<<5; return (int32_t)seed/2147483648.f; }

  void block(const float *in, float *out) {         // exactly N samples
    for (int i = 0; i < NPARAM; i++) { float t = g_par[i]; sm[i] += (t - sm[i])*.35f; if (fabsf(t-sm[i]) < 1e-4f) sm[i] = t; }
    const float *p = sm;
    float gthr = db(p[GATE]);
    for (int i = 0; i < N; i++) {
      float x = hp0.run(in[i]), a = fabsf(x);
      gate = std::max(a, gate*.99985f);
      float g = std::clamp((gate/gthr - .7f)/.3f, 0.f, 1.f);
      dry[i] = x*g;
    }
    trk.feed(dry, N);
    float pitch = p[PITCH], formant = p[FORMANT];
    if (g_par[TARGET] > 40) {                       // aim for a pitch instead of moving by a fixed step
      float up = std::clamp(12*log2f(g_par[TARGET]/(trk.hz > 0 ? trk.hz : 120.f)), -12.f, 12.f);
      formant = 1 + (formant-1)*std::clamp(up/7, 0.f, 1.f);   // a speaker who is already there keeps their own throat
      pitch = std::clamp(pitch + up, -14.f, 14.f);
    }
    bool layer = p[L_MIX] > .001f;
    if (layer || g_par[TARGET] > 40 || fabsf(pitch) > .01f || fabsf(formant-1) > .005f) s1.run(dry, t1, pitch, formant);
    else { s1.live = false; memcpy(t1, dry, sizeof t1); }
    if (layer) s2.run(dry, t2, p[L_PITCH], p[L_FORMANT]); else { s2.live = false; memset(t2, 0, sizeof t2); }

    hp.pass(p[HIGHPASS], true); lp.pass(p[LOWPASS], false);
    lo.shelf(220, p[LOW], false); hi.shelf(3200, p[HIGH], true);
    float dr = 1 + p[DRIVE]*p[DRIVE]*24, drn = 1/powf(dr, .6f), g = db(p[GAIN]);
    float lm = p[L_MIX], wt = g_par[ON] > .5f ? 1.f : 0.f;
    for (int i = 0; i < N; i++) {
      float x = t1[i]*(1 - .4f*lm) + t2[i]*lm;
      br += (fabsf(x) - br)*.004f;
      if (p[BREATH] > .001f) x += air.run(rnd())*br*p[BREATH]*.35f;
      if (p[VOC] > .001f) x = x*(1-p[VOC]) + voc.run(x, p[VOC_HZ], p[VOC_NOISE], rnd())*p[VOC];
      if (p[GROWL] > .001f) {                       // throat rattle: uneven slow flutter
        p_gr += p[GROWL_HZ]*(1 + .25f*rasp)/SR; if (p_gr >= 1) p_gr -= 1;
        p_gr2 += p[GROWL_HZ]*.497f/SR; if (p_gr2 >= 1) p_gr2 -= 1;
        rasp += (rnd()*12 - rasp)*.002f;
        float m = .5f + .35f*sinf(TAU*p_gr) + .15f*sinf(TAU*p_gr2);
        x *= 1 - p[GROWL]*(1-m)*1.2f;
      }
      if (p[RING] > .001f) { p_ring += p[RING_HZ]/SR; if (p_ring >= 1) p_ring -= 1; x *= 1 - p[RING] + p[RING]*1.4f*sinf(TAU*p_ring); }
      if (p[DRIVE] > .001f) x = (tanhf(x*dr + .12f) - tanhf(.12f))*drn;
      if (p[COMB] > .001f) { float d = comb.get(std::max(2.f, p[COMB_MS]*SR/1000)); comb.put(x + d*p[COMB_FB]); x = x*(1-.5f*p[COMB]) + d*p[COMB]; } else comb.put(0);
      cho.put(x);
      if (p[CHORUS] > .001f) {
        p_ch += .6f/SR; if (p_ch >= 1) p_ch -= 1;
        x += p[CHORUS]*.7f*(cho.get(700 + 190*sinf(TAU*p_ch)) + cho.get(1130 + 230*sinf(TAU*p_ch*2 + 2)));
      }
      x = hi.run(lo.run(lp.run(hp.run(x))));
      float e = echo.get(p[ECHO_MS]*SR/1000); echo.put(p[ECHO] > .001f ? x + e*p[ECHO_FB] : 0);
      x += e*p[ECHO];
      float r = verb.run(p[VERB] > .001f ? x : 0, p[VERB_SIZE]);
      x = x*(1 - .4f*p[VERB]) + r*p[VERB];
      x = dc.run(x);
      float a = fabsf(x*g);                         // steady level, so a whisper and a roar both carry
      comp += (a - comp)*(a > comp ? .004f : .0002f);
      float cg = comp > .12f ? powf(comp/.12f, -.6f) : 1.f;
      x *= g*cg;
      wet += (wt - wet)*.002f;
      x = x*wet + dry[i]*(1-wet);
      float pk = fabsf(x)*lim; if (pk > .89f) lim *= .89f/pk; else lim += (1-lim)*.0004f;
      out[i] = std::isfinite(x) ? std::clamp(x*lim, -.9f, .9f) : 0.f;
    }
  }
};

struct Fifo {                                       // one writer, one reader
  static constexpr unsigned M = 1<<15; float b[M]; std::atomic<unsigned> w{0}, r{0};
  unsigned have() const { return w.load(std::memory_order_acquire) - r.load(std::memory_order_acquire); }
  void push(const float *x, unsigned n) { unsigned p = w; if (M - have() < n) return; for (unsigned i = 0; i < n; i++) b[(p+i)%M] = x[i]; w.store(p+n, std::memory_order_release); }
  void pop(float *x, unsigned n) { unsigned p = r; for (unsigned i = 0; i < n; i++) x[i] = b[(p+i)%M]; r.store(p+n, std::memory_order_release); }
  void skip(unsigned n) { r.store(r + n, std::memory_order_release); }
};

struct Voice {                                      // any chunk size in, blocks through, FIFO out
  Chain ch; DenoiseState *dn = rnnoise_create(nullptr);
  Fifo raw, clean;
  ~Voice() { rnnoise_destroy(dn); }
  template <class F> void feed(const float *x, unsigned n, F &&emit) {
    if (g_par[DENOISE] > .5f || raw.have()) {
      raw.push(x, n);
      float a[480];
      while (raw.have() >= 480) {
        raw.pop(a, 480); 
        for (float &v : a) v *= 32768; 
        rnnoise_process_frame(dn, a, a);
        for (float &v : a) v /= 32768;
        clean.push(a, 480);
      }
      if (g_par[DENOISE] <= .5f && raw.have()) { unsigned k = raw.have(); raw.pop(a, k); clean.push(a, k); }
    } else clean.push(x, n);
    float i[Chain::N], o[Chain::N];
    while (clean.have() >= (unsigned)Chain::N) { clean.pop(i, Chain::N); ch.block(i, o); emit(o, Chain::N); }
  }
};

// ---------------------------------------------------------------- PipeWire
struct Out { Fifo f; pw_stream *s = nullptr; spa_hook h{}; bool primed = false; std::atomic<bool> live{false}; };
struct App {
  pw_thread_loop *loop = nullptr; pw_context *ctx = nullptr; pw_core *core = nullptr;
  pw_stream *cap = nullptr; spa_hook caph{}, coreh{};
  Out mic, mon; Voice voice; std::string source, preset = "clean"; bool monitor = false;
};
static App *g;
// Who is really listening: links leaving our virtual microphone.
static std::map<uint32_t, uint32_t> g_links;         // link -> listening node
static std::map<uint32_t, std::string> g_nodes; static std::mutex g_mx;
// Games whose microphone is moved to Greyvox by itself, as soon as they open one.
static std::vector<std::string> g_apps = {"greymarch", "daedric", "skyrim"};
static pw_registry *g_reg; static pw_proxy *g_meta;
static bool is_game(std::string n) {
  for (char &c : n) c = (char)tolower((unsigned char)c);
  for (auto &a : g_apps) if (!a.empty() && n.find(a) != std::string::npos) return true;
  return false;
}
static void connect_game(uint32_t id) { if (g_meta) pw_metadata_set_property((pw_metadata *)g_meta, id, "target.object", "Spa:String", "greyvox_mic"); }
static void on_global(void *, uint32_t id, uint32_t, const char *type, uint32_t, const spa_dict *p) {
  if (!p) return;
  if (!strcmp(type, PW_TYPE_INTERFACE_Metadata)) {
    const char *n = spa_dict_lookup(p, PW_KEY_METADATA_NAME);
    if (g_meta || !n || strcmp(n, "default")) return;
    g_meta = (pw_proxy *)pw_registry_bind(g_reg, id, type, PW_VERSION_METADATA, 0);
    for (auto &[i, name] : g_nodes) if (is_game(name)) connect_game(i);
    return;
  }
  if (!strcmp(type, PW_TYPE_INTERFACE_Node)) {
    const char *c = spa_dict_lookup(p, PW_KEY_MEDIA_CLASS), *a = spa_dict_lookup(p, PW_KEY_APP_NAME), *n = spa_dict_lookup(p, PW_KEY_NODE_NAME);
    if (!c || strcmp(c, "Stream/Input/Audio")) return;
    std::string name = a ? a : n ? n : "an app";
    { std::lock_guard l(g_mx); g_nodes[id] = name; }
    if (is_game(name)) connect_game(id);
    return;
  }
  if (strcmp(type, PW_TYPE_INTERFACE_Link) || !g->mic.s) return;
  const char *to = spa_dict_lookup(p, PW_KEY_LINK_INPUT_NODE);
  const char *n = spa_dict_lookup(p, PW_KEY_LINK_OUTPUT_NODE);
  if (n && (uint32_t)atoi(n) == pw_stream_get_node_id(g->mic.s)) { std::lock_guard l(g_mx); g_links[id] = to ? atoi(to) : 0; }
}
static void on_global_gone(void *, uint32_t id) { std::lock_guard l(g_mx); g_links.erase(id); g_nodes.erase(id); }
static std::atomic<bool> g_quit{false};

static float peak(std::atomic<float> &m, const float *x, unsigned n) {
  float p = m*.93f; for (unsigned i = 0; i < n; i++) p = std::max(p, fabsf(x[i])); m = p; return p;
}
static void on_capture(void *) {
  _mm_setcsr(_mm_getcsr() | 0x8040);                // no slow denormals in the tails
  pw_buffer *b; 
  while ((b = pw_stream_dequeue_buffer(g->cap))) {
    spa_data &d = b->buffer->datas[0];
    if (d.data && d.chunk->size) {
      const float *x = (const float *)((char *)d.data + d.chunk->offset); unsigned n = d.chunk->size/4;
      peak(g_in, x, n);
      g->voice.feed(x, n, [](const float *o, unsigned k) {
        peak(g_out, o, k);
        if (g->mic.live) g->mic.f.push(o, k);
        if (g->mon.live) g->mon.f.push(o, k);
      });
    }
    pw_stream_queue_buffer(g->cap, b);
  }
}
static void on_play(void *ud) {
  Out &o = *(Out *)ud;
  pw_buffer *b = pw_stream_dequeue_buffer(o.s); if (!b) return;
  spa_data &d = b->buffer->datas[0];
  if (d.data) {
    unsigned n = d.maxsize/4; if (b->requested) n = std::min<unsigned>(n, b->requested);
    float *x = (float *)d.data;
    unsigned have = o.f.have(), want = n + Chain::N;
    if (have > want + 1536) { o.f.skip(have - want); have = want; }   // never let delay pile up
    if (!o.primed && have >= want) o.primed = true;
    if (o.primed && have >= n) o.f.pop(x, n);
    else { if (o.primed) { g_underruns++; o.primed = false; } memset(x, 0, n*4); }
    d.chunk->offset = 0; d.chunk->stride = 4; d.chunk->size = n*4;
  }
  pw_stream_queue_buffer(o.s, b);
}
static void on_state(void *ud, pw_stream_state, pw_stream_state now, const char *err) {
  Out *o = (Out *)ud;
  if (o) { o->live = now == PW_STREAM_STATE_STREAMING; }
  if (now == PW_STREAM_STATE_ERROR) fprintf(stderr, "greyvox: stream error: %s\n", err ? err : "?");
}
static pw_stream_events ev_cap() { pw_stream_events e{}; e.version = PW_VERSION_STREAM_EVENTS; e.process = on_capture; e.state_changed = on_state; return e; }
static pw_stream_events ev_out() { pw_stream_events e{}; e.version = PW_VERSION_STREAM_EVENTS; e.process = on_play; e.state_changed = on_state; return e; }
static const pw_stream_events EV_CAP = ev_cap(), EV_OUT = ev_out();

static int attach(pw_stream *s, pw_direction dir, int flags) {
  uint8_t buf[1024]; spa_pod_builder b = SPA_POD_BUILDER_INIT(buf, sizeof buf);
  spa_audio_info_raw i{}; i.format = SPA_AUDIO_FORMAT_F32; i.rate = SR; i.channels = 1; i.position[0] = SPA_AUDIO_CHANNEL_MONO;
  const spa_pod *p[1] = { spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &i) };
  return pw_stream_connect(s, dir, PW_ID_ANY, (pw_stream_flags)(flags | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS), p, 1);
}
static bool open_capture() {
  if (g->cap) { spa_hook_remove(&g->caph); pw_stream_destroy(g->cap); g->cap = nullptr; }
  pw_properties *p = pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Communication",
    PW_KEY_APP_NAME, "Greyvox", PW_KEY_NODE_NAME, "greyvox_input", PW_KEY_NODE_DESCRIPTION, "Greyvox input",
    PW_KEY_NODE_LATENCY, "512/48000", PW_KEY_NODE_GROUP, "greyvox", PW_KEY_NODE_LINK_GROUP, "greyvox", nullptr);
  std::string t = g->source; const std::string mon = ".monitor";   // PulseAudio's name for "what this output plays"
  if (t.size() > mon.size() && t.ends_with(mon)) { t.resize(t.size() - mon.size()); pw_properties_set(p, PW_KEY_STREAM_CAPTURE_SINK, "true"); }
  if (!t.empty()) pw_properties_set(p, PW_KEY_TARGET_OBJECT, t.c_str());
  g->cap = pw_stream_new(g->core, "Greyvox input", p);
  if (!g->cap) return false;
  pw_stream_add_listener(g->cap, &g->caph, &EV_CAP, nullptr);
  return attach(g->cap, PW_DIRECTION_INPUT, PW_STREAM_FLAG_AUTOCONNECT) >= 0;
}
static bool open_mic() {
  g->mic.s = pw_stream_new(g->core, "Greyvox Microphone", pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CLASS, "Audio/Source",
    PW_KEY_NODE_NAME, "greyvox_mic", PW_KEY_NODE_DESCRIPTION, "Greyvox Microphone", PW_KEY_NODE_VIRTUAL, "true", PW_KEY_PRIORITY_SESSION, "50",
    PW_KEY_NODE_LATENCY, "512/48000", PW_KEY_NODE_GROUP, "greyvox", PW_KEY_NODE_LINK_GROUP, "greyvox", nullptr));
  if (!g->mic.s) return false;
  pw_stream_add_listener(g->mic.s, &g->mic.h, &EV_OUT, &g->mic);
  return attach(g->mic.s, PW_DIRECTION_OUTPUT, 0) >= 0;
}
static void set_monitor(bool on) {
  if (on == g->monitor) return;
  g->monitor = on;
  if (!on) { g->mon.live = false; spa_hook_remove(&g->mon.h); pw_stream_destroy(g->mon.s); g->mon.s = nullptr; return; }
  g->mon.primed = false; g->mon.f.skip(g->mon.f.have());
  g->mon.s = pw_stream_new(g->core, "Greyvox monitor", pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
    PW_KEY_APP_NAME, "Greyvox", PW_KEY_NODE_NAME, "greyvox_monitor", PW_KEY_NODE_LATENCY, "512/48000", nullptr));
  pw_stream_add_listener(g->mon.s, &g->mon.h, &EV_OUT, &g->mon);
  attach(g->mon.s, PW_DIRECTION_OUTPUT, PW_STREAM_FLAG_AUTOCONNECT);
}
static void on_core_error(void *, uint32_t id, int, int res, const char *msg) {
  fprintf(stderr, "greyvox: pipewire: %s\n", msg);
  if (id == PW_ID_CORE && res == -EPIPE) g_quit = true;   // sound server went away
}

// ---------------------------------------------------------------- control socket
static std::string esc(const std::string &s) { std::string o; for (char c : s) { if (c == '"' || c == '\\') o += '\\'; if ((unsigned char)c >= 32) o += c; } return o; }
static std::string status() {
  std::map<std::string, int> who;
  { std::lock_guard l(g_mx); for (auto &[k, n] : g_links) { auto i = g_nodes.find(n); who[i == g_nodes.end() ? "an app" : i->second]++; } }
  std::string apps; for (auto &[n, c] : who) apps += (apps.empty() ? "\"" : ",\"") + esc(n) + "\"";
  std::ostringstream o;
  o << "{\"ok\":true,\"preset\":\"" << esc(g->preset) << "\",\"mic\":\"" << esc(g->source) << "\",\"monitor\":" << (g->monitor ? "true" : "false")
    << ",\"in\":" << g_in << ",\"out\":" << g_out << ",\"in_use\":" << (who.empty() ? "false" : "true") << ",\"apps\":[" << apps << "]" << ",\"dropouts\":" << g_underruns << ",\"params\":{";
  for (int i = 0; i < NPARAM; i++) o << (i ? "," : "") << '"' << DEFS[i].name << "\":" << g_par[i];
  o << "}}"; return o.str();
}
static std::string command(const std::string &line) {
  std::istringstream is(line); std::string c; is >> c;
  if (c == "status") return status();
  if (c == "quit") { g_quit = true; return "{\"ok\":true}"; }
  if (c == "set") { std::string k, v; is >> k >> v; return set_param(k, v) ? status() : "{\"ok\":false,\"error\":\"bad setting\"}"; }
  if (c == "load") {                                // load NAME key=value ... ; unnamed voice settings go back to default
    std::string kv; is >> g->preset; bool ok = true;
    float keep[NPARAM]; for (int i = 0; i < NPARAM; i++) keep[i] = DEFS[i].def;
    std::vector<std::pair<std::string,std::string>> set;
    while (is >> kv) { auto e = kv.find('='); if (e == std::string::npos) ok = false; else set.emplace_back(kv.substr(0, e), kv.substr(e+1)); }
    for (int i = 0; i < NPARAM; i++) if (!DEFS[i].global) {
      bool named = false; for (auto &s : set) named |= s.first == DEFS[i].name;
      if (!named) g_par[i] = keep[i];
    }
    for (auto &s : set) ok &= set_param(s.first, s.second);
    return ok ? status() : "{\"ok\":false,\"error\":\"bad setting in preset\"}";
  }
  if (c == "monitor" || c == "mic") {
    std::string v; is >> v; pw_thread_loop_lock(g->loop);
    if (c == "monitor") set_monitor(v == "1"); else { g->source = v == "default" ? "" : v; open_capture(); }
    pw_thread_loop_unlock(g->loop); return status();
  }
  return "{\"ok\":false,\"error\":\"unknown command\"}";
}
static int serve(const std::string &path) {
  int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); sockaddr_un a{}; a.sun_family = AF_UNIX;
  if (path.size() >= sizeof a.sun_path) return -1;
  strcpy(a.sun_path, path.c_str());
  if (connect(s, (sockaddr *)&a, sizeof a) == 0) { fprintf(stderr, "greyvox: already running\n"); close(s); return -2; }
  close(s); unlink(path.c_str());
  s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0); umask(077);
  if (bind(s, (sockaddr *)&a, sizeof a) || listen(s, 8)) { perror("greyvox: socket"); return -1; }
  return s;
}

// ---------------------------------------------------------------- main
static int offline() {                              // raw f32 mono 48 kHz in, same out (used by the tests)
  _mm_setcsr(_mm_getcsr() | 0x8040);
  auto v = std::make_unique<Voice>(); float x[512]; size_t n;
  while ((n = fread(x, 4, 512, stdin)) > 0) v->feed(x, n, [](const float *o, unsigned k) { fwrite(o, 4, k, stdout); });
  return 0;
}
int main(int argc, char **argv) {
  for (int i = 0; i < NPARAM; i++) g_par[i] = DEFS[i].def;
  bool off = false; std::string source;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i]; auto e = a.find('=');
    if (a == "--offline") off = true;
    else if (a.rfind("--mic=", 0) == 0) source = a.substr(6);
    else if (a.rfind("--apps=", 0) == 0) { g_apps.clear(); std::istringstream l(a.substr(7)); for (std::string w; std::getline(l, w, ',');) g_apps.push_back(w); }
    else if (e == std::string::npos || !set_param(a.substr(0, e), a.substr(e+1))) { fprintf(stderr, "greyvox: bad argument %s\n", argv[i]); return 2; }
  }
  if (off) return offline();
  const char *rt = getenv("XDG_RUNTIME_DIR"); if (!rt) { fprintf(stderr, "greyvox: XDG_RUNTIME_DIR is not set\n"); return 1; }
  const char *sp = getenv("GREYVOX_SOCKET"); std::string path = sp ? sp : std::string(rt) + "/greyvox.sock";
  int srv = serve(path); if (srv < 0) return srv == -2 ? 3 : 1;
  signal(SIGPIPE, SIG_IGN); auto stop = [](int) { g_quit = true; }; signal(SIGINT, stop); signal(SIGTERM, stop);

  pw_init(nullptr, nullptr);
  auto app = std::make_unique<App>(); g = app.get(); g->source = source;
  g->loop = pw_thread_loop_new("greyvox", nullptr);
  g->ctx = pw_context_new(pw_thread_loop_get_loop(g->loop), nullptr, 0);
  pw_thread_loop_lock(g->loop); pw_thread_loop_start(g->loop);
  g->core = pw_context_connect(g->ctx, nullptr, 0);
  pw_core_events ce{}; ce.version = PW_VERSION_CORE_EVENTS; ce.error = on_core_error;
  bool ok = g->core; if (ok) { pw_core_add_listener(g->core, &g->coreh, &ce, nullptr); ok = open_capture() && open_mic(); }
  spa_hook regh{}; pw_registry_events re{}; re.version = PW_VERSION_REGISTRY_EVENTS; re.global = on_global; re.global_remove = on_global_gone;
  if (ok) { g_reg = pw_core_get_registry(g->core, PW_VERSION_REGISTRY, 0); pw_registry_add_listener(g_reg, &regh, &re, nullptr); }
  pw_thread_loop_unlock(g->loop);
  if (!ok) { fprintf(stderr, "greyvox: cannot reach PipeWire\n"); unlink(path.c_str()); return 1; }

  while (!g_quit) {
    pollfd pf{srv, POLLIN, 0}; if (poll(&pf, 1, 250) <= 0) continue;
    int c = accept4(srv, nullptr, nullptr, SOCK_CLOEXEC); if (c < 0) continue;
    timeval tv{0, 200000}; setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    std::string l; char b[1024]; ssize_t n;
    while (l.find('\n') == std::string::npos && l.size() < 8192 && (n = read(c, b, sizeof b)) > 0) l.append(b, n);
    std::string r = command(l.substr(0, l.find('\n'))) + "\n"; (void)!write(c, r.data(), r.size()); close(c);
  }
  unlink(path.c_str()); close(srv);
  pw_thread_loop_stop(g->loop);
  if (g->mon.s) pw_stream_destroy(g->mon.s);
  if (g->mic.s) pw_stream_destroy(g->mic.s);
  if (g->cap) pw_stream_destroy(g->cap);
  spa_hook_remove(&regh); if (g_meta) pw_proxy_destroy(g_meta);
  pw_proxy_destroy((pw_proxy *)g_reg);
  pw_core_disconnect(g->core); pw_context_destroy(g->ctx); pw_thread_loop_destroy(g->loop); pw_deinit();
  return 0;
}
