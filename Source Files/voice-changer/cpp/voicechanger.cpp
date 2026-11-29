// Voice Changer native engine.
//
// Approach: OpenSL ES objects in a process share static, per-interface vtables inside
// libOpenSLES.so. We create throwaway objects to learn the vtable addresses, then patch a few
// function pointers in those vtables. That lets us observe every recorder Discord's media engine
// creates, track the buffers it enqueues, and process each captured buffer in place before the
// engine's own callback sees it. No PLT/inline hooking library is needed.
//
// Hooked: SLEngineItf::CreateAudioRecorder, SLObjectItf::GetInterface / Destroy,
//         SLAndroidSimpleBufferQueueItf::Enqueue / Clear / RegisterCallback.
//
// Only recorder queues are touched. Player queues share the same vtable, so every hook
// passes through anything it does not recognise.

#include <SLES/OpenSLES.h>
#include <SLES/OpenSLES_Android.h>
#include <android/log.h>
#include <jni.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define TAG "VoiceChanger"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

namespace {

// ---------------------------------------------------------------------------------------------
// DSP: delay-line pitch shifter (two crossfaded taps). Real-time safe: no allocation after
// Configure(), no locks. Mono int16 in place. Latency is about half the window (~10 ms).
// This shifts formants along with pitch (chipmunk / deep-voice character). Formant-preserving
// shifting would need PSOLA or LPC and is a later step.
// ---------------------------------------------------------------------------------------------
class PitchShifter {
 public:
  void Configure(int sampleRate) {
    window_ = std::max(64, sampleRate / 50);  // 20 ms
    size_t size = 1;
    while (size < static_cast<size_t>(window_) * 4) size <<= 1;
    buf_.assign(size, 0.0f);
    mask_ = static_cast<int64_t>(size) - 1;
    w_ = 0;
    phase_ = 0.0f;
  }

  void Process(int16_t* x, size_t n, float ratio) {
    if (buf_.empty()) return;
    const float W = static_cast<float>(window_);
    const float half = W * 0.5f;
    for (size_t i = 0; i < n; ++i) {
      buf_[w_ & mask_] = static_cast<float>(x[i]) * (1.0f / 32768.0f);

      const float d1 = phase_;
      float d2 = phase_ + half;
      if (d2 >= W) d2 -= W;
      // Triangular gains that always sum to 1 and are 0 where a tap wraps.
      const float g1 = 1.0f - std::fabs(2.0f * d1 / W - 1.0f);
      const float g2 = 1.0f - std::fabs(2.0f * d2 / W - 1.0f);

      float y = g1 * Tap(d1) + g2 * Tap(d2);
      y = std::max(-1.0f, std::min(1.0f, y));
      x[i] = static_cast<int16_t>(std::lrintf(y * 32767.0f));

      // Delay shrinks when ratio > 1 (pitch up), grows when ratio < 1 (pitch down).
      phase_ += 1.0f - ratio;
      if (phase_ >= W) phase_ -= W;
      if (phase_ < 0.0f) phase_ += W;
      ++w_;
    }
  }

 private:
  float Tap(float d) const {
    const float fl = std::floor(d);
    const float frac = d - fl;
    const int64_t idx = w_ - static_cast<int64_t>(fl) - 2;  // +2: stay safely behind the writer
    const float a = buf_[idx & mask_];
    const float b = buf_[(idx - 1) & mask_];
    return a * (1.0f - frac) + b * frac;
  }

  std::vector<float> buf_;
  int64_t mask_ = 0;
  int64_t w_ = 0;
  int window_ = 960;
  float phase_ = 0.0f;
};

// ---------------------------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------------------------
std::atomic<bool> g_enabled{false};
std::atomic<float> g_ratio{1.0f};

struct Buf {
  int16_t* ptr;
  uint32_t bytes;
};

// One per recorder Discord creates. Intentionally never freed: a callback may still be in
// flight after Destroy, and the leak is a few hundred bytes per voice session.
struct Rec {
  uint32_t rate = 0, channels = 0, bits = 0;
  SLObjectItf obj = nullptr;
  SLAndroidSimpleBufferQueueItf bq = nullptr;
  slAndroidSimpleBufferQueueCallback cb = nullptr;
  void* ctx = nullptr;
  std::mutex mu;
  std::deque<Buf> pending;
  PitchShifter shifter;
  uint64_t callbacks = 0;
  int peak = 0;
  std::chrono::steady_clock::time_point lastLog{};
};

std::mutex g_mu;
std::unordered_map<const void*, Rec*> g_byObj;
std::unordered_map<const void*, Rec*> g_byBq;

std::mutex g_installMu;
bool g_installed = false;

decltype(SLEngineItf_::CreateAudioRecorder) g_origCreateRec = nullptr;
decltype(SLObjectItf_::GetInterface) g_origGetInterface = nullptr;
decltype(SLObjectItf_::Destroy) g_origDestroy = nullptr;
decltype(SLAndroidSimpleBufferQueueItf_::Enqueue) g_origEnqueue = nullptr;
decltype(SLAndroidSimpleBufferQueueItf_::Clear) g_origClear = nullptr;
decltype(SLAndroidSimpleBufferQueueItf_::RegisterCallback) g_origRegisterCallback = nullptr;

Rec* FindByObj(SLObjectItf o) {
  std::lock_guard<std::mutex> l(g_mu);
  auto it = g_byObj.find(static_cast<const void*>(o));
  return it == g_byObj.end() ? nullptr : it->second;
}

Rec* FindByBq(SLAndroidSimpleBufferQueueItf q) {
  std::lock_guard<std::mutex> l(g_mu);
  auto it = g_byBq.find(static_cast<const void*>(q));
  return it == g_byBq.end() ? nullptr : it->second;
}

// ---------------------------------------------------------------------------------------------
// Per-buffer processing (runs on OpenSL's callback thread)
// ---------------------------------------------------------------------------------------------
void ProcessBuffer(Rec& r, const Buf& b) {
  ++r.callbacks;
  const size_t n = b.bytes / 2;
  const bool ok = r.bits == 16 && r.channels == 1 && n > 0 &&
                  (reinterpret_cast<uintptr_t>(b.ptr) % 2 == 0);
  if (ok) {
    int pk = 0;
    for (size_t i = 0; i < n; ++i) pk = std::max(pk, std::abs(static_cast<int>(b.ptr[i])));
    r.peak = std::max(r.peak, pk);
    if (g_enabled.load(std::memory_order_relaxed)) {
      r.shifter.Process(b.ptr, n, g_ratio.load(std::memory_order_relaxed));
    }
  }

  const auto now = std::chrono::steady_clock::now();
  if (now - r.lastLog > std::chrono::seconds(2)) {
    r.lastLog = now;
    LOGI("capture rate=%u ch=%u bits=%u callbacks=%llu buf=%uB peak=%.3f enabled=%d ratio=%.3f%s",
         r.rate, r.channels, r.bits, static_cast<unsigned long long>(r.callbacks), b.bytes,
         r.peak / 32768.0, g_enabled.load() ? 1 : 0, g_ratio.load(),
         ok ? "" : " (format unsupported: passthrough)");
    r.peak = 0;
  }
}

void RecCallback(SLAndroidSimpleBufferQueueItf bq, void* pctx) {
  Rec* rec = static_cast<Rec*>(pctx);
  Buf b{nullptr, 0};
  slAndroidSimpleBufferQueueCallback cb;
  void* ctx;
  {
    std::lock_guard<std::mutex> l(rec->mu);
    if (!rec->pending.empty()) {
      b = rec->pending.front();
      rec->pending.pop_front();
    }
    cb = rec->cb;
    ctx = rec->ctx;
  }
  if (b.ptr) ProcessBuffer(*rec, b);
  if (cb) cb(bq, ctx);  // the engine now reads the (possibly modified) buffer
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
SLresult H_CreateRecorder(SLEngineItf self, SLObjectItf* pRecorder, SLDataSource* src,
                          SLDataSink* snk, SLuint32 n, const SLInterfaceID* ids,
                          const SLboolean* req) {
  SLresult res = g_origCreateRec(self, pRecorder, src, snk, n, ids, req);
  if (res == SL_RESULT_SUCCESS && pRecorder && *pRecorder && snk && snk->pLocator &&
      snk->pFormat &&
      *static_cast<SLuint32*>(snk->pLocator) == SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE) {
    Rec* rec = new Rec();
    rec->obj = *pRecorder;
    if (*static_cast<SLuint32*>(snk->pFormat) == SL_DATAFORMAT_PCM) {
      auto* f = static_cast<SLDataFormat_PCM*>(snk->pFormat);
      rec->rate = f->samplesPerSec / 1000;  // milliHertz -> Hz
      rec->channels = f->numChannels;
      rec->bits = f->bitsPerSample;
    }
    rec->shifter.Configure(rec->rate ? static_cast<int>(rec->rate) : 16000);
    {
      std::lock_guard<std::mutex> l(g_mu);
      g_byObj[static_cast<const void*>(rec->obj)] = rec;
    }
    LOGI("recorder created: rate=%u ch=%u bits=%u", rec->rate, rec->channels, rec->bits);
  }
  return res;
}

SLresult H_GetInterface(SLObjectItf self, const SLInterfaceID iid, void* pInterface) {
  SLresult res = g_origGetInterface(self, iid, pInterface);
  if (res == SL_RESULT_SUCCESS && pInterface && iid &&
      std::memcmp(iid, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, sizeof(*SL_IID_ANDROIDSIMPLEBUFFERQUEUE)) ==
          0) {
    if (Rec* rec = FindByObj(self)) {
      auto bq = *static_cast<SLAndroidSimpleBufferQueueItf*>(pInterface);
      rec->bq = bq;
      std::lock_guard<std::mutex> l(g_mu);
      g_byBq[static_cast<const void*>(bq)] = rec;
      LOGI("recorder buffer queue attached");
    }
  }
  return res;
}

void H_Destroy(SLObjectItf self) {
  Rec* rec = nullptr;
  {
    std::lock_guard<std::mutex> l(g_mu);
    auto it = g_byObj.find(static_cast<const void*>(self));
    if (it != g_byObj.end()) {
      rec = it->second;
      g_byObj.erase(it);
      if (rec->bq) g_byBq.erase(static_cast<const void*>(rec->bq));
    }
  }
  if (rec) {
    std::lock_guard<std::mutex> l(rec->mu);
    rec->pending.clear();
    LOGI("recorder destroyed");
  }
  g_origDestroy(self);
}

SLresult H_Enqueue(SLAndroidSimpleBufferQueueItf self, const void* buf, SLuint32 size) {
  Rec* rec = FindByBq(self);
  if (!rec) return g_origEnqueue(self, buf, size);
  {
    std::lock_guard<std::mutex> l(rec->mu);
    rec->pending.push_back(Buf{const_cast<int16_t*>(static_cast<const int16_t*>(buf)), size});
  }
  SLresult res = g_origEnqueue(self, buf, size);
  if (res != SL_RESULT_SUCCESS) {
    std::lock_guard<std::mutex> l(rec->mu);
    if (!rec->pending.empty()) rec->pending.pop_back();
  }
  return res;
}

SLresult H_Clear(SLAndroidSimpleBufferQueueItf self) {
  Rec* rec = FindByBq(self);
  SLresult res = g_origClear(self);
  if (rec) {
    std::lock_guard<std::mutex> l(rec->mu);
    rec->pending.clear();
  }
  return res;
}

SLresult H_RegisterCallback(SLAndroidSimpleBufferQueueItf self,
                            slAndroidSimpleBufferQueueCallback cb, void* ctx) {
  Rec* rec = FindByBq(self);
  if (!rec) return g_origRegisterCallback(self, cb, ctx);
  {
    std::lock_guard<std::mutex> l(rec->mu);
    rec->cb = cb;
    rec->ctx = ctx;
  }
  // Our trampoline gets the Rec as its context; it forwards to the engine's real callback.
  return g_origRegisterCallback(self, cb ? &RecCallback : nullptr, cb ? static_cast<void*>(rec) : ctx);
}

// ---------------------------------------------------------------------------------------------
// vtable patching
// ---------------------------------------------------------------------------------------------
struct MapInfo {
  int prot = -1;
  std::string path;
};

MapInfo QueryMap(uintptr_t addr) {
  MapInfo info;
  FILE* f = fopen("/proc/self/maps", "re");
  if (!f) return info;
  char line[1024];
  while (fgets(line, sizeof line, f)) {
    unsigned long long lo = 0, hi = 0;
    char perms[8] = {0};
    char path[512] = {0};
    int got = sscanf(line, "%llx-%llx %7s %*s %*s %*s %511s", &lo, &hi, perms, path);
    if (got >= 3 && addr >= lo && addr < hi) {
      info.prot = 0;
      if (perms[0] == 'r') info.prot |= PROT_READ;
      if (perms[1] == 'w') info.prot |= PROT_WRITE;
      if (perms[2] == 'x') info.prot |= PROT_EXEC;
      if (got == 4) info.path = path;
      break;
    }
  }
  fclose(f);
  return info;
}

template <typename Fn>
bool PatchSlot(Fn* slot, Fn replacement, Fn* original, const char* name) {
  const uintptr_t addr = reinterpret_cast<uintptr_t>(slot);
  const MapInfo mi = QueryMap(addr);
  // Safety: the vtable must live in the system OpenSL ES library, not a heap object.
  if (mi.prot < 0 || mi.path.find("libOpenSLES") == std::string::npos) {
    LOGE("refusing to patch %s: slot not in libOpenSLES (%s)", name, mi.path.c_str());
    return false;
  }
  const long ps = sysconf(_SC_PAGESIZE);
  const uintptr_t page = addr & ~static_cast<uintptr_t>(ps - 1);
  if (mprotect(reinterpret_cast<void*>(page), static_cast<size_t>(ps), PROT_READ | PROT_WRITE) != 0) {
    LOGE("mprotect RW failed for %s", name);
    return false;
  }
  *original = *slot;
  *slot = replacement;
  mprotect(reinterpret_cast<void*>(page), static_cast<size_t>(ps), mi.prot);
  LOGI("patched %s", name);
  return true;
}

bool Install() {
  std::lock_guard<std::mutex> lk(g_installMu);
  if (g_installed) return true;

  SLObjectItf engineObj = nullptr, mixObj = nullptr, playerObj = nullptr;
  SLEngineItf engine = nullptr;
  SLAndroidSimpleBufferQueueItf bq = nullptr;
  SLObjectItf_* objVt = nullptr;
  SLEngineItf_* engVt = nullptr;
  SLAndroidSimpleBufferQueueItf_* bqVt = nullptr;
  bool ok = false;

  do {
    if (slCreateEngine(&engineObj, 0, nullptr, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) {
      LOGE("slCreateEngine failed (engine may already exist; restart the app with the plugin enabled)");
      break;
    }
    if ((*engineObj)->Realize(engineObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) break;
    if ((*engineObj)->GetInterface(engineObj, SL_IID_ENGINE, &engine) != SL_RESULT_SUCCESS) break;
    if ((*engine)->CreateOutputMix(engine, &mixObj, 0, nullptr, nullptr) != SL_RESULT_SUCCESS) break;
    if ((*mixObj)->Realize(mixObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) break;

    SLDataLocator_AndroidSimpleBufferQueue locBq = {SL_DATALOCATOR_ANDROIDSIMPLEBUFFERQUEUE, 1};
    SLDataFormat_PCM fmt = {SL_DATAFORMAT_PCM,         1,
                            SL_SAMPLINGRATE_44_1,      SL_PCMSAMPLEFORMAT_FIXED_16,
                            SL_PCMSAMPLEFORMAT_FIXED_16, SL_SPEAKER_FRONT_CENTER,
                            SL_BYTEORDER_LITTLEENDIAN};
    SLDataSource src = {&locBq, &fmt};
    SLDataLocator_OutputMix locOm = {SL_DATALOCATOR_OUTPUTMIX, mixObj};
    SLDataSink snk = {&locOm, nullptr};
    const SLInterfaceID ids[1] = {SL_IID_ANDROIDSIMPLEBUFFERQUEUE};
    const SLboolean req[1] = {SL_BOOLEAN_TRUE};
    if ((*engine)->CreateAudioPlayer(engine, &playerObj, &src, &snk, 1, ids, req) != SL_RESULT_SUCCESS) break;
    if ((*playerObj)->Realize(playerObj, SL_BOOLEAN_FALSE) != SL_RESULT_SUCCESS) break;
    if ((*playerObj)->GetInterface(playerObj, SL_IID_ANDROIDSIMPLEBUFFERQUEUE, &bq) != SL_RESULT_SUCCESS) break;

    // The interface handle points at a pointer to the shared static vtable.
    objVt = const_cast<SLObjectItf_*>(*engineObj);
    engVt = const_cast<SLEngineItf_*>(*engine);
    bqVt = const_cast<SLAndroidSimpleBufferQueueItf_*>(*bq);
    ok = true;
  } while (false);

  // Tear down probe objects through the still-unpatched vtables.
  if (playerObj) (*playerObj)->Destroy(playerObj);
  if (mixObj) (*mixObj)->Destroy(mixObj);
  if (engineObj) (*engineObj)->Destroy(engineObj);
  if (!ok) return false;

  bool patched = true;
  patched &= PatchSlot(&engVt->CreateAudioRecorder, &H_CreateRecorder, &g_origCreateRec, "CreateAudioRecorder");
  patched &= PatchSlot(&objVt->GetInterface, &H_GetInterface, &g_origGetInterface, "GetInterface");
  patched &= PatchSlot(&objVt->Destroy, &H_Destroy, &g_origDestroy, "Destroy");
  patched &= PatchSlot(&bqVt->Enqueue, &H_Enqueue, &g_origEnqueue, "Enqueue");
  patched &= PatchSlot(&bqVt->Clear, &H_Clear, &g_origClear, "Clear");
  patched &= PatchSlot(&bqVt->RegisterCallback, &H_RegisterCallback, &g_origRegisterCallback, "RegisterCallback");

  g_installed = patched;
  LOGI(patched ? "installed" : "install incomplete");
  return patched;
}

}  // namespace

// ---------------------------------------------------------------------------------------------
// JNI (class dev.local.voicechanger.NativeVoice)
// ---------------------------------------------------------------------------------------------
extern "C" {

JNIEXPORT jboolean JNICALL Java_dev_local_voicechanger_NativeVoice_nativeInstall(JNIEnv*, jclass) {
  return Install() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_dev_local_voicechanger_NativeVoice_nativeSetParams(JNIEnv*, jclass,
                                                                               jboolean enabled,
                                                                               jfloat semitones) {
  const float st = std::max(-12.0f, std::min(12.0f, static_cast<float>(semitones)));
  g_ratio.store(std::pow(2.0f, st / 12.0f));
  g_enabled.store(enabled == JNI_TRUE);
}

}  // extern "C"
