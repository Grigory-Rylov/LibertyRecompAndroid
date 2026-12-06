#include <rex/audio/rus_overlay.h>

#include <cstring>
#include <algorithm>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <rex/cvar.h>
#include <rex/audio/handoff_trace.h>
#include <rex/logging/macros.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
}

REXCVAR_DEFINE_STRING(rus_dub_path, "", "Audio",
                      "Directory with RU voice sidecars (<hash16>.xma/.wav/.raw); empty = off");

namespace rex::audio {

namespace {
// vgmstream rage_aud no-header IMA (low nibble first) tables — bit-exact match
// with the offline generator (verified 30.11: 0 mismatch on 37190 samples).
constexpr int16_t kImaStep[90] = {
    7,    8,    9,    10,   11,   12,   13,   14,   16,   17,   19,   21,   23,
    25,   28,   31,   34,   37,   41,   45,   50,   55,   60,   66,   73,   80,
    88,   97,   107,  118,  130,  143,  157,  173,  190,  209,  230,  253,  279,
    307,  337,  371,  408,  449,  494,  544,  598,  658,  724,  796,  876,  963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767, 0};
constexpr int8_t kImaIdx[16] = {-1, -1, -1, -1, 2, 4, 6, 8,
                                -1, -1, -1, -1, 2, 4, 6, 8};
constexpr int64_t kImaStateStep = 4096;
constexpr uint32_t kSidImaMarker = 0xFFFFFFFFu;

// xma2encode RIFF contract: data chunk = N * 2048-byte blocks cut from a
// continuous bit reservoir. The fmt nBlockAlign field is NOT the block size
// (xma2encode writes 2); the 2048 contract is what the whisper-verified host
// proof (decode_repro_xma2) feeds to the decoder. Each block yields one
// VARIABLE-length frame (multiples of 512; measured 3072..19968).
constexpr int64_t kXma2PacketBytes = 2048;
constexpr int64_t kXma2SamplesPerPacket = 512;  // emit frame granularity
constexpr size_t kXma2ExtSize = 34;   // XMA2WAVEFORMATEX
constexpr int64_t kXma2FmtMinSize = 52;  // 18-byte WAVEFORMATEX + 34 ext

int16_t Xma2F2S16(float v) {  // same conversion as the whisper-verified host proof
  int s = int(v * 32767.0f);
  if (s > 32767) s = 32767;
  if (s < -32768) s = -32768;
  return int16_t(s);
}

std::mutex g_states_mutex;
std::FILE* g_states_file = nullptr;

// Defined further down, once Manifest is in scope.
bool ReadImaState(int64_t state_off, int64_t ima_sample, int32_t* hist, int* idx) {
  std::lock_guard<std::mutex> lock(g_states_mutex);
  if (!g_states_file) {
    return false;
  }
  const int64_t k = ima_sample / kImaStateStep;
  if (std::fseek(g_states_file, long(state_off + k * 5), SEEK_SET) != 0) {
    return false;
  }
  unsigned char st[5];
  if (std::fread(st, 1, 5, g_states_file) != 5) {
    return false;
  }
  *hist = int32_t(uint32_t(st[0]) | (uint32_t(st[1]) << 8) | (uint32_t(st[2]) << 16) |
                  (uint32_t(st[3]) << 24));
  *idx = st[4];
  return true;
}
}  // namespace

uint64_t RusHash64(const uint8_t* p, size_t n) {
  // FNV-1a 64.
  uint64_t h = 1469598103934665603ULL;
  for (size_t i = 0; i < n; i++) {
    h ^= p[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static uint32_t RdLE32(const uint8_t* b) {
  return uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
}

static uint16_t RdLE16(const uint8_t* b) { return uint16_t(b[0] | (b[1] << 8)); }

RusStream* RusStream::OpenByName(const std::string& dir, const std::string& name) {
  // Selection order: .xma (native XMA2 sidecar) wins if present; only when it
  // is absent fall back to the legacy .wav / .raw logic.
  const std::string xma_path = dir + "/" + name + ".xma";
  if (std::FILE* probe = std::fopen(xma_path.c_str(), "rb")) {
    std::fclose(probe);
    auto* sx = new RusStream();
    if (sx->OpenXma2(xma_path)) {
      return sx;
    }
    REXAPU_WARN("rus_dub: {}.xma present but not a valid xma2encode RIFF; no fallback", name);
    delete sx;
    return nullptr;  // .xma presence alone decides — never play a stale .wav
  }
  std::FILE* f = std::fopen((dir + "/" + name + ".wav").c_str(), "rb");
  if (!f) {
    return nullptr;
  }
  auto* s = new RusStream();
  uint8_t riff[12];
  if (std::fread(riff, 1, 12, f) == 12 && !std::memcmp(riff, "RIFF", 4) &&
      !std::memcmp(riff + 8, "WAVE", 4)) {
    int channels = 0;
    int bits = 0;
    int64_t rate = 32000;
    int64_t data_off = -1;
    int64_t data_sz = 0;
    while (true) {
      uint8_t ch[8];
      if (std::fread(ch, 1, 8, f) != 8) {
        break;
      }
      const int32_t csz = int32_t(RdLE32(ch + 4));
      if (!std::memcmp(ch, "fmt ", 4)) {
        uint8_t fmt[16] = {};
        if (std::fread(fmt, 1, csz < 16 ? size_t(csz) : 16, f) > 0 && csz >= 16) {
          channels = RdLE16(fmt + 2);
          rate = RdLE32(fmt + 4);
          bits = RdLE16(fmt + 14);
        }
      } else if (!std::memcmp(ch, "data", 4)) {
        data_off = std::ftell(f);
        data_sz = csz;
        break;
      } else {
        std::fseek(f, (csz + 1) & ~1, SEEK_CUR);
      }
    }
    if (data_off >= 0 && (channels == 1 || channels == 2) && bits == 16) {
      s->file_ = f;
      s->path_ = dir + "/" + name + ".wav";
      s->data_off_ = data_off;
      s->total_samples_ = data_sz / (2 * channels);
      s->channels_ = channels;
      s->rate_ = int32_t(rate);
      s->trace_ = name.find("tail") != std::string::npos;
      REXAPU_INFO("rus_dub: opened {} ch={} rate={} samples={}", name, channels, rate,
                  s->total_samples_);
      return s;
    }
  }
  std::fclose(f);
  delete s;
  return nullptr;
}

RusStream* RusStream::Open(const std::string& dir, uint64_t hash) {
  char name[64];
  std::snprintf(name, sizeof(name), "%016llx", static_cast<unsigned long long>(hash));
  if (auto* s = OpenByName(dir, name)) {
    s->hash_ = hash;
    return s;
  }
  // Raw little-endian mono s16 at 32k.
  std::FILE* f = std::fopen((std::string(dir) + "/" + name + ".raw").c_str(), "rb");
  if (f) {
    auto* s = new RusStream();
    s->hash_ = hash;
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    s->file_ = f;
    s->path_ = std::string(dir) + "/" + name + ".raw";
    s->raw_ = true;
    s->data_off_ = 0;
    s->total_samples_ = sz / 2;
    s->channels_ = 1;
    s->rate_ = 32000;
    REXAPU_INFO("rus_dub: opened {}.raw samples={}", name, s->total_samples_);
    return s;
  }
  return nullptr;
}

RusStream* RusStream::Clone() const {
  if (xma2_) {
    if (xma2_path_.empty()) {
      return nullptr;
    }
    std::FILE* f = std::fopen(xma2_path_.c_str(), "rb");
    if (!f) {
      return nullptr;
    }
    auto* s = new RusStream();
    s->hash_ = hash_;
    s->xma2_file_ = f;
    s->xma2_path_ = xma2_path_;
    s->xma2_data_off_ = xma2_data_off_;
    s->xma2_bytes_ = xma2_bytes_;
    s->xma2_npkts_ = xma2_npkts_;
    s->xma2_file_rate_ = xma2_file_rate_;
    s->channels_ = channels_;
    s->rate_ = rate_;
    s->total_samples_ = total_samples_;
    std::memcpy(s->xma2_ext_, xma2_ext_, kXma2ExtSize);
    s->xma2_tab_ = xma2_tab_;  // block->sample table is file data, not stream state
    s->xma2_ = true;
    s->trace_ = trace_;
    s->xma2_fifo_.reserve(size_t(16) * kXma2SamplesPerPacket * size_t(channels_));
    s->xma2_emit_pos_ = -1;  // clones start at the bind position, not here
    s->play_ = play_;        // same shared voice: same playhead
    if (!s->Xma2OpenDecoder()) {
      s->CloseXma2();
      delete s;
      return nullptr;
    }
    return s;
  }
  if (ima_) {
    if (ima_path_.empty()) {
      return nullptr;
    }
    std::FILE* f = std::fopen(ima_path_.c_str(), "rb");
    if (!f) {
      return nullptr;
    }
    auto* s = new RusStream();
    s->ima_file_ = f;
    s->ima_path_ = ima_path_;
    s->ima_off_ = ima_off_;
    s->ima_bytes_ = ima_bytes_;
    s->ima_state_off_ = ima_state_off_;
    s->total_samples_ = total_samples_;
    s->ima_target_rate_ = ima_target_rate_;
    s->ima_ = true;
    s->trace_ = trace_;
    s->play_ = play_;  // same shared voice: same playhead
    return s;
  }
  if (path_.empty()) {
    return nullptr;
  }
  std::FILE* f = std::fopen(path_.c_str(), "rb");
  if (!f) {
    return nullptr;
  }
  auto* s = new RusStream();
  s->hash_ = hash_;
  s->file_ = f;
  s->path_ = path_;
  s->raw_ = raw_;
  s->data_off_ = data_off_;
  s->total_samples_ = total_samples_;
  s->channels_ = channels_;
  s->rate_ = rate_;
  s->trace_ = trace_;
  s->play_ = play_;  // same shared voice: same playhead
  return s;
}

void RusStream::WriteSilence(uint8_t* raw_frame, bool is_stereo) {
  static const int kSamples = 512;
  auto* out = reinterpret_cast<uint16_t*>(raw_frame);
  for (int32_t i = 0; i < kSamples; i++) {
    if (is_stereo) {
      out[i * 2 + 0] = 0;
      out[i * 2 + 1] = 0;
    } else {
      out[i] = 0;
    }
  }
}

bool RusStream::FillFrame(uint8_t* raw_frame, bool is_stereo) {
  static const int kSamples = 512;  // XmaContext::kSamplesPerFrame
  // Single-emitter arbitration: while another clone of this voice leads, this
  // one must emit SILENCE (not fall back — falling back leaks stock English).
  if (!EmitAllowed()) {
    WriteSilence(raw_frame, is_stereo);
    return true;
  }
  if (ima_) {
    if (!ImaDecode(raw_frame, is_stereo)) {
      return false;
    }
    PublishPlayhead();
    return true;
  }
  if (xma2_) {
    if (!Xma2Fill(raw_frame, is_stereo)) {
      return false;  // sidecar exhausted: caller falls back
    }
    PublishPlayhead();
    return true;
  }
  // File-domain read + linear resample to the voice's guest rate (RU sidecars
  // are 32 kHz; tail/ambient voices arm at 24/44.1 kHz — emitting raw 512
  // file samples per frame would run them pitched-up and burn the shared
  // playhead fast, so resample instead of gating them out).
  int16_t buf[kSamples];
  std::memset(buf, 0, sizeof(buf));
  if (file_ && cursor_ < total_samples_) {
    const int gr = guest_rate_ > 0 ? guest_rate_ : 32000;
    const int step_num = gr < 32000 ? 32000 : gr;   // file steps per frame = 512*32000/gr
    const int step_den = gr < 32000 ? gr : 32000;
    const int32_t in_need = int32_t((int64_t(kSamples - 1) * step_num) / step_den) + 2;
    const int64_t avail = total_samples_ - cursor_;
    const int32_t got = int32_t(avail < in_need ? avail : in_need);
    if (std::fseek(file_, data_off_ + cursor_ * 2 * channels_, SEEK_SET) != 0) {
      return false;
    }
    int16_t fbuf[900];
    if (channels_ == 1) {
      if (std::fread(fbuf, 2, size_t(got), file_) != size_t(got)) {
        return false;
      }
    } else {
      int16_t st[kSamples * 4];
      if (std::fread(st, 4, size_t(got), file_) != size_t(got)) {
        return false;
      }
      for (int32_t i = 0; i < got; i++) {
        fbuf[i] = int16_t((int32_t(st[i * 2]) + int32_t(st[i * 2 + 1])) / 2);
      }
    }
    const double finv = double(step_den) / double(step_num * kSamples);
    for (int32_t i = 0; i < kSamples; i++) {
      const double fpos = i * (double(step_num) / double(step_den));
      const int32_t i0 = int32_t(fpos);
      const double fr = fpos - i0;
      const int32_t i1 = i0 + 1 < got ? i0 + 1 : i0;
      const int32_t s = int32_t(fbuf[i0] + (fbuf[i1] - fbuf[i0]) * fr + (fr >= 0 ? 0.5 : -0.5));
      buf[i] = int16_t(s > 32767 ? 32767 : (s < -32768 ? -32768 : s));
    }
    // Advance by the exact frame step (512*32000/gr), not `got` (+1 guard
    // sample): otherwise the head runs 1.002x and EOF lands early.
    cursor_ += int64_t(kSamples) * step_num / step_den;
    (void)finv;
  } else if (!file_) {
    return false;
  }

  auto* out = reinterpret_cast<uint16_t*>(raw_frame);
  for (int32_t i = 0; i < kSamples; i++) {
    const uint16_t v = uint16_t(buf[i]);
    const uint16_t be = uint16_t((v << 8) | (v >> 8));  // ConvertFrame emits big endian
    if (is_stereo) {
      out[i * 2 + 0] = be;
      out[i * 2 + 1] = be;
    } else {
      out[i] = be;
    }
  }
  // Publish past-EOF cursor too: the done gate (emit-once) must fire even
  // when this frame fell off the end of the sidecar.
  PublishPlayhead();
  return true;
}

// Resume the decoder at the snapshot at/ before IMA sample `ima_sample`.
// IMA here is continuous nibble-packed (no block header words — verified
// bit-exact against vgmstream rage_aud on 37190 samples, 30.11).
int64_t RusStream::SeekState(int64_t ima_sample) {
  if (ima_sample < 0) {
    ima_sample = 0;
  }
  if (ima_sample > total_samples_) {
    ima_sample = total_samples_;
  }
  int64_t k = ima_sample / kImaStateStep;
  int32_t hist = 0;
  int idx = 0;
  if (!ReadImaState(ima_state_off_, k * kImaStateStep, &hist, &idx)) {
    k = 0;
    hist = 0;
    idx = 0;
  }
  ima_hist_ = hist;
  ima_idx_ = idx < 0 ? 0 : (idx > 88 ? 88 : idx);
  int64_t pos = k * kImaStateStep;
  ima_decoded_ = pos;
  // nibble-walk to target (max kImaStateStep steps)
  unsigned char byte = 0;
  int byte_loaded = -1;
  while (pos < ima_sample) {
    const int byte_idx = int(pos >> 1);
    if (byte_idx != byte_loaded) {
      if (std::fseek(ima_file_, long(ima_off_ + byte_idx), SEEK_SET) != 0 ||
          std::fread(&byte, 1, 1, ima_file_) != 1) {
        break;
      }
      byte_loaded = byte_idx;
    }
    const int nib = int((pos & 1) ? (byte >> 4) : (byte & 0x0F));
    const int step = kImaStep[ima_idx_];
    int diff = step >> 3;
    if (nib & 1) diff += step >> 2;
    if (nib & 2) diff += step >> 1;
    if (nib & 4) diff += step;
    if (nib & 8) diff = -diff;
    int32_t v = ima_hist_ + diff;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    ima_hist_ = v;
    ima_idx_ += kImaIdx[nib];
    if (ima_idx_ < 0) ima_idx_ = 0;
    if (ima_idx_ > 88) ima_idx_ = 88;
    ima_decoded_ = ++pos;
  }
  ima_emit_pos_ = ima_decoded_ * guest_rate_ / ima_target_rate_;
  return ima_decoded_;
}

// One XMA frame = 512 samples at the GUEST rate (pkt*512 emit domain).
// Consume the IMA slice that maps to [cursor_, cursor_+512) and nearest-
// resample ima_target_rate_ -> guest_rate_.
bool RusStream::ImaDecode(uint8_t* raw_frame, bool is_stereo) {
  static const int kSamples = 512;
  const int gr = guest_rate_ > 0 ? guest_rate_ : 32000;
  const int64_t want = cursor_;
  // Guest seek/rewind lands in the emit domain (pkt * 512). Map to IMA samples
  // via target/guest and resync the nibble decoder when the jump is not linear.
  const int64_t want_ima = want * ima_target_rate_ / gr;
  const int64_t cur_ima = ima_emit_pos_ * ima_target_rate_ / gr;
  if (want != ima_emit_pos_ &&
      (want < ima_emit_pos_ || want_ima - cur_ima > kImaStateStep)) {
    SeekState(want_ima);
  }
  const int64_t ima_start = ima_decoded_;
  const int64_t ima_end = (want + kSamples + 1) * ima_target_rate_ / gr + 2;
  if (ima_end < ima_start) {
    // rare: emit mapping moved backwards within tolerance; emit silence this
    // frame (next guest rebind will resync)
    std::memset(raw_frame, 0, 512 * (is_stereo ? 4 : 2));
    ima_emit_pos_ = want + kSamples;
    cursor_ = ima_emit_pos_;
    return true;
  }
  int16_t tmp[1024];  // covers 512*44100/32000+2 = 708 worst-case at 44.1k
  int64_t n = 0;
  unsigned char byte = 0;
  int byte_loaded = -1;
  while (ima_decoded_ < ima_end && ima_decoded_ < total_samples_) {
    const int64_t rel = ima_decoded_ - ima_start;
    const int byte_idx = int((ima_start + rel) >> 1);
    if (byte_idx != byte_loaded) {
      if (std::fseek(ima_file_, long(ima_off_ + byte_idx), SEEK_SET) != 0 ||
          std::fread(&byte, 1, 1, ima_file_) != 1) {
        break;
      }
      byte_loaded = byte_idx;
    }
    const int nib = int(((ima_start + rel) & 1) ? (byte >> 4) : (byte & 0x0F));
    const int step = kImaStep[ima_idx_];
    int diff = step >> 3;
    if (nib & 1) diff += step >> 2;
    if (nib & 2) diff += step >> 1;
    if (nib & 4) diff += step;
    if (nib & 8) diff = -diff;
    int32_t v = ima_hist_ + diff;
    if (v > 32767) v = 32767;
    if (v < -32768) v = -32768;
    ima_hist_ = v;
    ima_idx_ += kImaIdx[nib];
    if (ima_idx_ < 0) ima_idx_ = 0;
    if (ima_idx_ > 88) ima_idx_ = 88;
    if (n < 1024) tmp[n] = int16_t(v);
    n++;
    ima_decoded_++;
  }
  auto* out = reinterpret_cast<uint16_t*>(raw_frame);
  for (int i = 0; i < kSamples; i++) {
    // IMA index for emit sample (want + i): same target/guest mapping as
    // want_ima/ima_end/SeekState above (guest domain is pkt*512, NOT 32 kHz).
    int64_t sidx = ((want + i) * ima_target_rate_ / gr) - ima_start;
    if (sidx < 0) sidx = 0;
    int16_t smp = 0;
    if (sidx < n) {
      smp = tmp[sidx];
    } else if (n > 0) {
      smp = tmp[n - 1];  // past sub EOF -> hold last (then silence next frame)
    }
    const uint16_t v = uint16_t(smp);
    const uint16_t be = uint16_t((v << 8) | (v >> 8));  // big endian for guest
    if (is_stereo) {
      out[i * 2 + 0] = be;
      out[i * 2 + 1] = be;
    } else {
      out[i] = be;
    }
  }
  ima_emit_pos_ = want + kSamples;
  cursor_ = ima_emit_pos_;
  return true;
}

// ---- XMA2 sidecar: FFmpeg AV_CODEC_ID_XMA2 on xma2encode RIFF output ------
// Proven bit-clean on host (decode_repro_xma2 + whisper). fmt is standard
// WAVEFORMATEX: tag 0x166 @0, nChannels @2, rate @4; the 34-byte
// XMA2WAVEFORMATEX lives at fmt[18,18+34) and becomes the decoder extradata.
// xma2encode writes nBlockAlign=2 (not the packet size), so the 2048-byte
// packet contract is verified against the data chunk size instead.

bool RusStream::Xma2OpenDecoder() {
  const AVCodec* c = avcodec_find_decoder(AV_CODEC_ID_XMA2);
  if (!c) {
    REXAPU_WARN("rus_dub: XMA2 decoder not registered in codec_list");
    return false;
  }
  xma2_avctx_ = avcodec_alloc_context3(c);
  if (!xma2_avctx_) {
    return false;
  }
  xma2_avctx_->extradata =
      static_cast<uint8_t*>(av_malloc(kXma2ExtSize + AV_INPUT_BUFFER_PADDING_SIZE));
  if (!xma2_avctx_->extradata) {
    return false;
  }
  std::memset(xma2_avctx_->extradata, 0, kXma2ExtSize + AV_INPUT_BUFFER_PADDING_SIZE);
  std::memcpy(xma2_avctx_->extradata, xma2_ext_, kXma2ExtSize);
  xma2_avctx_->extradata_size = int(kXma2ExtSize);
  xma2_avctx_->sample_rate = xma2_file_rate_;
  xma2_avctx_->channels = channels_;
  xma2_avctx_->channel_layout = channels_ == 2 ? AV_CH_LAYOUT_STEREO : AV_CH_LAYOUT_MONO;
  xma2_avctx_->block_align = int(kXma2PacketBytes);  // drives log2_frame_size
  if (avcodec_open2(xma2_avctx_, c, nullptr) < 0) {
    REXAPU_WARN("rus_dub: avcodec_open2(XMA2) failed rate={} ch={}", xma2_file_rate_,
                channels_);
    return false;
  }
  xma2_frame_ = av_frame_alloc();
  return xma2_frame_ != nullptr;
}

void RusStream::CloseXma2() {
  if (xma2_frame_) {
    av_frame_free(&xma2_frame_);
  }
  if (xma2_avctx_) {
    avcodec_free_context(&xma2_avctx_);
  }
  if (xma2_file_) {
    std::fclose(xma2_file_);
    xma2_file_ = nullptr;
  }
  xma2_ = false;
}

bool RusStream::OpenXma2(const std::string& path) {
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) {
    return false;
  }
  uint8_t hdr[12];
  bool ok = std::fread(hdr, 1, 12, f) == 12 && !std::memcmp(hdr, "RIFF", 4) &&
            !std::memcmp(hdr + 8, "WAVE", 4);
  uint8_t fmt[64] = {};
  int64_t fmt_sz = 0;
  int64_t data_off = -1;
  int64_t data_sz = 0;
  while (ok) {
    uint8_t chdr[8];
    if (std::fread(chdr, 1, 8, f) != 8) {
      break;
    }
    const int64_t csz = int64_t(RdLE32(chdr + 4));
    const int64_t padded = (csz + 1) & ~int64_t(1);
    if (!std::memcmp(chdr, "fmt ", 4)) {
      const int64_t take = csz < int64_t(sizeof(fmt)) ? csz : int64_t(sizeof(fmt));
      if (std::fread(fmt, 1, size_t(take), f) != size_t(take) ||
          std::fseek(f, padded - take, SEEK_CUR) != 0) {
        ok = false;
        break;
      }
      fmt_sz = csz;
    } else if (!std::memcmp(chdr, "data", 4)) {
      data_off = std::ftell(f);
      data_sz = csz;
      break;
    } else if (std::fseek(f, padded, SEEK_CUR) != 0) {
      break;  // xma2encode files carry a `seek` chunk before data
    }
  }
  const int nch = ok && fmt_sz >= kXma2FmtMinSize ? int(RdLE16(fmt + 2)) : 0;
  const int32_t rate = ok && fmt_sz >= kXma2FmtMinSize ? int32_t(RdLE32(fmt + 4)) : 0;
  if (!ok || fmt_sz < kXma2FmtMinSize || data_off < 0 || (nch != 1 && nch != 2) ||
      rate < 8000 || rate > 192000 || data_sz < kXma2PacketBytes ||
      data_sz % kXma2PacketBytes != 0) {
    std::fclose(f);
    return false;
  }
  xma2_file_ = f;
  xma2_path_ = path;
  xma2_data_off_ = data_off;
  xma2_bytes_ = data_sz;
  xma2_npkts_ = data_sz / kXma2PacketBytes;
  xma2_file_rate_ = rate;
  channels_ = nch;
  rate_ = rate;
  std::memcpy(xma2_ext_, fmt + 18, kXma2ExtSize);
  // True total unknown until the shared block table reaches EOF (variable
  // frame sizes); total_samples_ is filled in from the table at EOF.
  total_samples_ = 0;
  xma2_tab_ = std::make_shared<Xma2Table>();
  xma2_tab_->cum.push_back(0);
  xma2_fifo_.reserve(size_t(16) * kXma2SamplesPerPacket * size_t(nch));
  xma2_ = true;
  if (!Xma2OpenDecoder()) {
    CloseXma2();  // releases ctx/frame and closes xma2_file_
    return false;
  }
  REXAPU_INFO("rus_dub: opened xma2 {} ch={} rate={} blocks={}", path, nch, rate,
              data_sz / kXma2PacketBytes);
  return true;
}

// Read + feed 2048-byte block `p`, drain the decoder (one frame per block).
// sink=true appends the samples to the FIFO; sink=false counts only (used by
// the table scan and by the warm-up discard of the straddling frame).
// Returns the decoded sample count, or -1 on IO/feed failure (desync).
// Caller must hold xma2_tab_->m whenever table consistency matters.
int64_t RusStream::Xma2FeedPacket(int64_t p, bool sink) {
  if (std::fseek(xma2_file_, long(xma2_data_off_ + p * kXma2PacketBytes), SEEK_SET) != 0) {
    return -1;
  }
  uint8_t pktbuf[kXma2PacketBytes];
  if (std::fread(pktbuf, 1, size_t(kXma2PacketBytes), xma2_file_) != size_t(kXma2PacketBytes)) {
    return -1;
  }
  AVPacket avpkt = {};  // reference to stack data (av_init_packet is deprecated here)
  avpkt.data = pktbuf;
  avpkt.size = int(kXma2PacketBytes);
  if (avcodec_send_packet(xma2_avctx_, &avpkt) < 0) {
    return -1;
  }
  int64_t ns_total = 0;
  const size_t chn = size_t(channels_);
  while (avcodec_receive_frame(xma2_avctx_, xma2_frame_) == 0) {
    const int ns = xma2_frame_->nb_samples;
    if (ns <= 0) {
      continue;
    }
    if (sink) {
      // XMA2 decodes to planar float; store s16 (interleaved when stereo).
      const float* l = reinterpret_cast<const float*>(xma2_frame_->extended_data[0]);
      const float* r = chn == 2 ? reinterpret_cast<const float*>(xma2_frame_->extended_data[1])
                                : nullptr;
      static int s_xma2_probe_logged = 0;
      if (s_xma2_probe_logged < 4) {
        s_xma2_probe_logged++;
        REXAPU_INFO("rus_dub xma2 probe fmt={} nb={} ch={} sr={} f0={} f1={}",
                    xma2_frame_->format, ns, int(chn), xma2_frame_->sample_rate,
                    l ? double(l[0]) : -999.0, l ? double(l[1]) : -999.0);
      }
      for (int i = 0; i < ns; i++) {
        xma2_fifo_.push_back(Xma2F2S16(l ? l[i] : 0.f));
        if (chn == 2) {
          xma2_fifo_.push_back(Xma2F2S16(r ? r[i] : (l ? l[i] : 0.f)));
        }
      }
    }
    ns_total += ns;
  }
  return ns_total;
}

// Top up the FIFO to `need_per_ch` samples per channel by feeding forward
// from the synced position; decode-only, never pops. Grows once (reserved in
// OpenXma2/Clone); compaction is in-place. Extends the shared block table
// while this stream is at the frontier. Caller holds xma2_tab_->m.
bool RusStream::Xma2RefillLocked(size_t need_per_ch) {
  const size_t chn = size_t(channels_);
  std::vector<uint32_t>& cum = xma2_tab_->cum;
  while ((xma2_fifo_.size() - xma2_fifo_pos_) < need_per_ch * chn && xma2_pkt_ < xma2_npkts_) {
    if (xma2_fifo_pos_ > 65536) {  // amortize: keep the read window small (no realloc)
      xma2_fifo_.erase(xma2_fifo_.begin(), xma2_fifo_.begin() + ptrdiff_t(xma2_fifo_pos_));
      xma2_fifo_pos_ = 0;
    }
    const int64_t ns = Xma2FeedPacket(xma2_pkt_, true);
    if (ns < 0) {
      break;  // IO/decode desync: emit what we have, later frames fall back
    }
    xma2_out_ += ns;
    if (cum.size() - 1 == size_t(xma2_pkt_)) {
      cum.push_back(uint32_t(xma2_out_));  // advance the shared frontier
    }
    xma2_pkt_++;
    if (xma2_pkt_ == xma2_npkts_) {
      total_samples_ = int64_t(cum.back());  // informational grand total at EOF
    }
  }
  if (xma2_fifo_pos_ == xma2_fifo_.size()) {
    xma2_fifo_.clear();  // drained: rewind without reallocating
    xma2_fifo_pos_ = 0;
  }
  return (xma2_fifo_.size() - xma2_fifo_pos_) >= need_per_ch * chn;
}

bool RusStream::Xma2Refill(size_t need_per_ch) {
  if (!xma2_tab_) {
    return false;
  }
  std::lock_guard<std::mutex> lock(xma2_tab_->m);
  return Xma2RefillLocked(need_per_ch);
}

// Reposition to FILE sample s. The stream is a bit reservoir, so the frame
// containing s decodes bit-exactly only after the decoder has consumed the
// block where it starts: warm up on q-1 (its straddling frame is garbage ->
// discarded) and refill from q. The shared cumulative table identifies q
// without re-scanning; it is append-only and grows as streams feed forward.
int64_t RusStream::Xma2SeekSample(int64_t s) {
  if (!xma2_tab_ || !xma2_avctx_) {
    return 0;
  }
  if (s < 0) {
    s = 0;
  }
  std::lock_guard<std::mutex> lock(xma2_tab_->m);
  std::vector<uint32_t>& cum = xma2_tab_->cum;
  // The table must cover s: feed forward from the synced position counting
  // samples. In practice the emitting clone sits at the frontier, so this is
  // the amortized cost of moving through the blob, never a re-scan.
  while (int64_t(cum.back()) <= s && xma2_pkt_ < xma2_npkts_) {
    const int64_t ns = Xma2FeedPacket(xma2_pkt_, false);
    if (ns < 0) {
      break;
    }
    xma2_out_ += ns;
    if (cum.size() - 1 == size_t(xma2_pkt_)) {
      cum.push_back(uint32_t(xma2_out_));
    }
    xma2_pkt_++;
  }
  if (s >= int64_t(cum.back()) && cum.size() - 1 == size_t(xma2_npkts_)) {
    // True EOF: nothing left to emit, Xma2Fill will fall back.
    xma2_fifo_.clear();
    xma2_fifo_pos_ = 0;
    xma2_pkt_ = xma2_npkts_;
    xma2_out_ = int64_t(cum.back());
    total_samples_ = xma2_out_;
    return s;
  }
  if (s > int64_t(cum.back())) {
    s = int64_t(cum.back());  // feed error before EOF: stop at the last known point
  }
  int64_t q = int64_t(std::upper_bound(cum.begin(), cum.end(), uint32_t(s)) - cum.begin()) - 1;
  if (q < 0) {
    q = 0;
  }
  if (q > xma2_npkts_ - 1) {
    q = xma2_npkts_ - 1;
  }
  xma2_fifo_.clear();
  xma2_fifo_pos_ = 0;
  avcodec_flush_buffers(xma2_avctx_);
  if (q > 0) {
    Xma2FeedPacket(q - 1, false);  // warm-up: the straddling frame is garbage
  }
  xma2_pkt_ = q;
  xma2_out_ = int64_t(cum[size_t(q)]);
  const int64_t skip = s - xma2_out_;
  if (skip > 0 && Xma2RefillLocked(size_t(skip))) {
    xma2_fifo_pos_ += size_t(skip) * size_t(channels_);
  }
  return s;
}

// One guest frame: 512 emit-domain samples at guest_rate_, mapped to the file
// timeline nearest-neighbor (identical scheme to the IMA branch). No heap
// allocation: decode grows the reserved FIFO, output is written in place.
bool RusStream::Xma2Fill(uint8_t* raw_frame, bool is_stereo) {
  static const int kSamples = 512;
  const int gr = guest_rate_ > 0 ? guest_rate_ : 32000;
  const int fr = xma2_file_rate_ > 0 ? xma2_file_rate_ : 32000;
  const int64_t want = cursor_;
  if (want != xma2_emit_pos_) {
    Xma2SeekSample(want * fr / gr);  // bind/seek/jump: reposition the decoder
    xma2_emit_pos_ = want;
  }
  const int64_t fbase = want * fr / gr;
  const int64_t fspan = (want + kSamples - 1) * fr / gr - fbase + 1;
  Xma2Refill(size_t(fspan));  // decode up to fspan samples/ch; may stop early at EOF
  const size_t avail = xma2_fifo_.size() - xma2_fifo_pos_;
  if (avail == 0) {
    return false;  // blocks exhausted: caller falls back (spec)
  }
  auto* out = reinterpret_cast<uint16_t*>(raw_frame);
  for (int i = 0; i < kSamples; i++) {
    int64_t fidx = (want + i) * fr / gr - fbase;  // == i*fr/gr (+ rounding)
    if (fidx < 0) {
      fidx = 0;
    }
    const size_t base = size_t(fidx) * size_t(channels_);
    int16_t smp = 0;  // zero-padded tail if a partial block ran out
    if (base + size_t(channels_) <= avail) {
      const int16_t* s = xma2_fifo_.data() + xma2_fifo_pos_ + base;
      smp = channels_ == 2 ? int16_t((int32_t(s[0]) + int32_t(s[1])) / 2) : s[0];
    }
    const uint16_t v = uint16_t(smp);
    const uint16_t be = uint16_t((v << 8) | (v >> 8));  // ConvertFrame emits big endian
    static int s_xma2_fill_logged = 0;
    if (i == 0 && s_xma2_fill_logged < 4) {
      s_xma2_fill_logged++;
      REXAPU_INFO("rus_dub xma2 fill probe want={} avail={} stereo={} smp0={} be0={:#x} chn={}",
                  want, avail, int(is_stereo), int(smp), be, int(channels_));
    }
    if (is_stereo) {
      out[i * 2 + 0] = be;
      out[i * 2 + 1] = be;
    } else {
      out[i] = be;
    }
  }
  const size_t drop = size_t(fspan) * size_t(channels_);
  xma2_fifo_pos_ += drop < avail ? drop : avail;
  xma2_emit_pos_ = want + kSamples;
  cursor_ = xma2_emit_pos_;
  return true;
}


namespace rus_overlay {

static std::mutex g_mutex;
static std::unordered_map<uint64_t, RusStream*> g_streams;  // nullptr = negative cache

RusStream* For(uint64_t hash) {
  std::lock_guard<std::mutex> lock(g_mutex);
  const auto it = g_streams.find(hash);
  if (it != g_streams.end()) {
    return it->second;
  }
  RusStream* s = nullptr;
  const std::string dir = REXCVAR_GET(rus_dub_path);
  if (!dir.empty()) {
    s = RusStream::Open(dir, hash);
  }
  g_streams.emplace(hash, s);
  return s;
}

namespace {
struct Manifest {
  bool loaded = false;
  bool ok = false;
  bool v2 = false;
  std::vector<uint64_t> hashes;                     // sorted
  std::vector<std::pair<uint32_t, uint32_t>> sids;  // stream id, packet idx
  std::vector<uint32_t> subs;                       // v2: subs.bin index (per rec)
  std::vector<std::string> names;
  struct Sub {
    uint32_t blob_idx = 0;
    uint64_t off = 0;
    uint32_t nbytes = 0;
    uint32_t nsamp = 0;
    uint32_t state_off = 0;
    uint32_t rate = 24000;
  };
  std::vector<Sub> sub_tbl;
  std::vector<std::string> blob_paths;  // blob_idx -> file
  std::string dir;
  std::unordered_map<uint64_t, RusStream*> open_cache;  // stream id -> stream
};
Manifest g_manifest;


RusStream* OpenImaStream(const std::string& blob_path, const Manifest::Sub& s) {
  std::FILE* f = std::fopen(blob_path.c_str(), "rb");
  if (!f) {
    REXAPU_WARN("rus_dub: cannot open blob {}", blob_path);
    return nullptr;
  }
  auto* st = new RusStream();
  st->ima_file_ = f;
  st->ima_path_ = blob_path;
  st->ima_off_ = int64_t(s.off);
  st->ima_bytes_ = int64_t(s.nbytes);
  st->ima_state_off_ = int64_t(s.state_off);
  st->total_samples_ = int64_t(s.nsamp);
  st->ima_target_rate_ = int32_t(s.rate ? s.rate : 24000);
  st->ima_ = true;
  return st;
}

void LoadManifestLocked(const std::string& dir) {
  g_manifest.loaded = true;
  std::FILE* f = std::fopen((dir + "/keys.bin").c_str(), "rb");
  if (!f) {
    REXAPU_WARN("rus_dub: cannot open {}/keys.bin", dir);
    return;
  }
  uint32_t nrec = 0, nname = 0;
  if (std::fread(&nrec, 4, 1, f) != 1 || std::fread(&nname, 4, 1, f) != 1 || !nrec ||
      nname > 100000) {
    REXAPU_WARN("rus_dub: bad keys.bin header nrec={} nname={}", nrec, nname);
    std::fclose(f);
    return;
  }
  uint32_t ver = 0, nsub = 0;
  if (std::fread(&ver, 4, 1, f) == 1 && std::fread(&nsub, 4, 1, f) == 1 && ver == 2 &&
      nsub < 4000000u) {
    g_manifest.v2 = true;
  } else {
    ver = 1;
    std::fseek(f, -8, SEEK_CUR);  // v1: names start right after the 2-word header
  }
  g_manifest.names.resize(nname);
  std::string buf;
  for (uint32_t i = 0; i < nname; i++) {
    buf.clear();
    int c;
    while ((c = std::fgetc(f)) > 0) {
      buf.push_back(char(c));
    }
    g_manifest.names[i] = buf;
  }
  g_manifest.hashes.resize(nrec);
  g_manifest.sids.resize(nrec);
  if (g_manifest.v2) {
    g_manifest.subs.resize(nrec);
  }
  for (uint32_t i = 0; i < nrec; i++) {
    uint64_t h;
    uint32_t sid, pkt, sub = 0;
    if (std::fread(&h, 8, 1, f) != 1 || std::fread(&sid, 4, 1, f) != 1 ||
        std::fread(&pkt, 4, 1, f) != 1 ||
        (g_manifest.v2 && std::fread(&sub, 4, 1, f) != 1)) {
      break;
    }
    g_manifest.hashes[i] = h;
    g_manifest.sids[i] = {sid, pkt};
    if (g_manifest.v2) {
      g_manifest.subs[i] = sub;
    }
  }
  std::fclose(f);
  if (g_manifest.v2) {
    g_manifest.dir = dir;
    // subs.bin: <I nsub> nsub * <IQIIII blob off nbytes nsamp state_off rate>
    std::FILE* sf = std::fopen((dir + "/subs.bin").c_str(), "rb");
    if (sf) {
      uint32_t ns = 0;
      if (std::fread(&ns, 4, 1, sf) == 1 && ns < 4000000u) {
        g_manifest.sub_tbl.resize(ns);
        for (uint32_t i = 0; i < ns; i++) {
          auto& e = g_manifest.sub_tbl[i];
          if (std::fread(&e.blob_idx, 4, 1, sf) != 1 || std::fread(&e.off, 8, 1, sf) != 1 ||
              std::fread(&e.nbytes, 4, 1, sf) != 1 || std::fread(&e.nsamp, 4, 1, sf) != 1 ||
              std::fread(&e.state_off, 4, 1, sf) != 1 || std::fread(&e.rate, 4, 1, sf) != 1) {
            g_manifest.sub_tbl.clear();
            break;
          }
        }
      }
      std::fclose(sf);
    }
    // blob files: names with ".ima.bin" suffix after the wav block; simpler:
    // every name ending .bin is a blob, in order.
    for (auto& n : g_manifest.names) {
      if (n.size() > 8 && n.compare(n.size() - 8, 8, ".ima.bin") == 0) {
        g_manifest.blob_paths.push_back(dir + "/" + n);
      }
    }
    if (g_manifest.sub_tbl.empty() && nsub) {
      REXAPU_WARN("rus_dub: subs.bin missing/truncated (nsub={})", nsub);
    }
    std::lock_guard<std::mutex> lock(g_states_mutex);
    if (!g_states_file) {
      g_states_file = std::fopen((dir + "/states.bin").c_str(), "rb");
      if (!g_states_file) {
        REXAPU_WARN("rus_dub: states.bin missing — IMA seeks will restart streams");
      }
    }
  }
  g_manifest.ok = !g_manifest.hashes.empty();
  REXAPU_INFO("rus_dub: manifest loaded recs={} streams={} v2={} subs={}",
              g_manifest.hashes.size(), g_manifest.names.size(), g_manifest.v2,
              g_manifest.sub_tbl.size());
}
}  // namespace

Binding Lookup(uint64_t hash) {
  Binding b;
  std::lock_guard<std::mutex> lock(g_mutex);
  const std::string dir = REXCVAR_GET(rus_dub_path);
  static bool reported = false;
  if (!reported) {
    reported = true;
    handoff::Record("rus-dub-cvar", 0, {uint64_t(dir.empty() ? 0 : 1)}, dir.c_str());
  }
  if (dir.empty()) {
    return b;
  }
  if (!g_manifest.loaded) {
    LoadManifestLocked(dir);
  }
  if (!g_manifest.ok) {
    return b;
  }
  const auto& hs = g_manifest.hashes;
  const auto it = std::lower_bound(hs.begin(), hs.end(), hash);
  if (it == hs.end() || *it != hash) {
    return b;
  }
  const size_t i = size_t(it - hs.begin());
  const uint32_t sid = g_manifest.sids[i].first;
  const uint32_t pkt = g_manifest.sids[i].second;
  if (g_manifest.v2 && sid == kSidImaMarker) {
    const uint32_t se = g_manifest.subs[i];
    if (se >= g_manifest.sub_tbl.size()) {
      return b;
    }
    const auto& s = g_manifest.sub_tbl[se];
    if (s.blob_idx >= g_manifest.blob_paths.size()) {
      return b;
    }
    const uint64_t key = (uint64_t(se) << 32) | 0x1BA00000u;
    auto oc = g_manifest.open_cache.find(key);
    RusStream* s2 = nullptr;
    if (oc != g_manifest.open_cache.end()) {
      s2 = oc->second;
    } else {
      s2 = OpenImaStream(g_manifest.blob_paths[s.blob_idx], s);
      g_manifest.open_cache.emplace(key, s2);
    }
    if (s2) {
      b.stream = s2;
      b.sample_off = int64_t(pkt) * 512;  // 32 kHz-domain seek (ima space)
      b.ima_seek = true;
    }
    return b;
  }
  auto oc = g_manifest.open_cache.find(sid);
  RusStream* s = nullptr;
  if (oc != g_manifest.open_cache.end()) {
    s = oc->second;
  } else {
    s = RusStream::OpenByName(dir, g_manifest.names[sid]);
    g_manifest.open_cache.emplace(sid, s);
  }
  if (s) {
    if (!s->play_) {
      s->play_ = std::make_shared<RusStream::PlayHead>();  // master gets the shared head
    }
    b.stream = s;
    b.sample_off = int64_t(pkt) * 512;
  }
  return b;
}

bool ShouldLog(uint64_t hash) {
  std::lock_guard<std::mutex> lock(g_mutex);
  static std::unordered_set<uint64_t> seen_unk;
  return seen_unk.insert(hash).second;
}

}  // namespace rus_overlay
}  // namespace rex::audio