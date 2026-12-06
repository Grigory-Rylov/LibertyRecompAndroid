/**
 * gta4-rus-dub: Russian voice overlay for the XMA decode pipeline.
 *
 * When the cvar Audio/rus_dub_path is set, each XmaContext probes a sidecar
 * PCM file keyed by a hash of its first input-buffer bytes:
 *     <rus_dub_path>/<hash16>.wav   (mono s16le 32 kHz, or s16le mono raw
 *                                    named .raw)
 * If the file exists, decoded frames for that stream are replaced by samples
 * from the sidecar (time-preserving, linear). Guest metadata, packets and the
 * decode state machine are untouched — only the PCM that leaves the decoder
 * differs. Missing files keep stock behavior.
 */
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <rex/audio/handoff_trace.h>

// FFmpeg types stay opaque here; rus_overlay.cpp owns the includes.
extern "C" {
struct AVCodecContext;
struct AVFrame;
}

namespace rex::audio {

struct XMA_CONTEXT_DATA;

class RusStream {
 public:
  // Loads <dir>/<hash>.wav|.raw. Returns nullptr on miss.
  static RusStream* Open(const std::string& dir, uint64_t hash);
  // Loads <dir>/<name>.wav (manifest-named stream). nullptr on miss.
  static RusStream* OpenByName(const std::string& dir, const std::string& name);

  // Independent per-context copy: own FILE* and cursor. A shared RusStream is
  // NOT safe across XmaContexts — each decode pulls 512 samples and would
  // advance the shared cursor, playing the voice fast/garbled when the same
  // stream is bound to several contexts.
  RusStream* Clone() const;

  // Shared playhead with single-emitter ownership and a live-clone registry.
  // Cutscenes arm several XmaContexts with SUCCESSIVE chunks of ONE blob about
  // 10 s apart, all bound (and pre-buffering) nearly simultaneously; if every
  // context streams its own chunk at once the same phrases play as several
  // delayed copies ("несколько инстансов"). Rule: exactly one clone emits —
  // the one whose cursor == the shared position, in chunk order. Late binders
  // wait; a clone behind the head skips already-heard audio. On a >3 s stall
  // (owner abandoned mid-chunk, skipped chunks) the head repositions to the
  // earliest pending chunk and the token frees.
  struct PlayHead {
    std::mutex m;
    int64_t pos = 0;               // blob-sample position being played
    RusStream* owner = nullptr;    // clone currently emitting
    int64_t last_ns = 0;           // last emit activity
    int64_t start_ns = 0;          // first acquire: wall-clock origin for re-sync
    bool done = false;             // stream played to EOF: emit-once (scene-tail streams rebind forever as game ambient)
    bool started = false;          // first binder armed the head: pos := its cursor (mid-stream scene heads bind at pkt>0; pos=0 would never match)
    int64_t start_pos = 0;         // base cursor of the first owner (32 kHz file domain; wc-done guard)
    std::vector<RusStream*> pending;  // live clones
  };
  std::shared_ptr<PlayHead> play_;
  uint64_t ctx_id_ = 0;
  bool registered_ = false;
  int64_t chunk_end_ = -1;  // blob-sample bound of the armed guest chunk
  bool trace_ = false;      // rus-tail-own event (scene-tail debugging only)
  static int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  // Bind-time: which context/chunk this clone streams; joins the registry.
  void SetBind(uint64_t ctx_id, int64_t start_sample, int64_t chunk_end) {
    ctx_id_ = ctx_id;
    if (start_sample >= 0) {
      // Re-arming while WE own the head must not rewind our emit cursor
      // (pkt-0 scene-tail voices re-bind every few seconds: resetting here
      // replayed the first 0.5 s over and over). Keep position, extend chunk.
      bool holding = false;
      if (play_) {
        std::lock_guard<std::mutex> lk(play_->m);
        holding = (play_->owner == this);
      }
      if (holding) {
        chunk_end_ = std::max(chunk_end, cursor_ + 32 * 512);
        // Scene heads (mid-stream interior reads, start_pos>0) may legitimately
        // re-bind behind the head when the guest re-reads the rpf entry: reset
        // the playhead to the new base. Tail voices (start_pos==0) keep the
        // emit-once contract - their replay is suppressed by `done`.
        if (play_ && start_sample < cursor_) {
          std::lock_guard<std::mutex> lk(play_->m);
          if (play_->start_pos > 0 && !play_->done) {
            play_->pos = start_sample;
            play_->start_pos = start_sample;
            play_->start_ns = 0;
            play_->last_ns = NowNs();
          }
        }
      } else {
        chunk_end_ = chunk_end;
        base_samples_ = start_sample;
        cursor_ = start_sample;
        if (ima_) {
          ima_emit_pos_ = start_sample;
        }
        if (xma2_) {
          xma2_emit_pos_ = -1;  // first fill re-seeks the decoder to cursor_
        }
      }
    } else {
      chunk_end_ = chunk_end;
    }
    if (play_) {
      std::lock_guard<std::mutex> lk(play_->m);
      if (!registered_) {
        play_->pending.push_back(this);
        registered_ = true;
      }
    }
  }
  void Unregister() {
    if (play_ && registered_) {
      registered_ = false;
      std::lock_guard<std::mutex> lk(play_->m);
      auto& v = play_->pending;
      v.erase(std::remove(v.begin(), v.end(), this), v.end());
      if (play_->owner == this) {
        play_->owner = nullptr;
      }
    }
  }
  // May this clone emit right now? Advances ownership state.
  bool EmitAllowed() {
    if (!play_) {
      return true;
    }
    PlayHead& ph = *play_;
    std::lock_guard<std::mutex> lk(ph.m);
    const int64_t now = NowNs();
    if (!ph.done && now - ph.last_ns > 3'000'000'000LL && !ph.pending.empty()) {
      // stalled: resume at the earliest chunk nobody has played yet
      int64_t mn = ph.pending[0]->cursor_;
      for (auto* c : ph.pending) {
        mn = std::min(mn, c->cursor_);
      }
      if (mn > ph.pos) {
        ph.pos = mn;  // never rewind: fresh clones sit at 0
      }
      ph.owner = nullptr;
      ph.last_ns = now;
    }
    if (!ph.done && ph.start_ns == 0) {
      ph.start_ns = now;
    }
    if (!ph.done && ph.start_ns != 0 && file_) {
      // Wall-clock re-sync: guest tail voices only pull a 0.5 s armed chunk
      // every few seconds (sparse packet arms), so the head crawls at 0.1x.
      // Jump the head to the real-time position once drift exceeds 3 s; the
      // next burst then emits the correct slice for the current moment.
      // Domain: wav cursor_/pos are file samples at 32 kHz. IMA/xma2 clones
      // publish in the guest emit domain (rate varies per clone) - they keep
      // pure guest pacing and skip this sync.
      const int64_t wc = (now - ph.start_ns) * 32000 / 1'000'000'000LL;
      if (wc > ph.pos + 3 * 32000) {
        if (ph.pos >= ph.start_pos && !(ph.start_pos > 0 && ph.pos >= total_samples_)) {
          // Mid-stream head (scene interior read at pkt>0): a past-EOF wc
          // jump must NOT mark the head done - the sidecar simply ends early
          // and later rebinds re-arm the same tail slice.
          ph.done = true;
        }
        ph.pos = total_samples_ > 0 && wc > total_samples_ ? total_samples_ : wc;
      }
    }
    if (ph.owner == this) {
      if (chunk_end_ >= 0 && cursor_ >= chunk_end_) {
        ph.owner = nullptr;  // chunk complete: hand the token on
      } else {
        ph.last_ns = now;
        return true;
      }
    }
    if (cursor_ < ph.pos) {  // already-heard region: skip forward
      cursor_ = ph.pos;
      // The skip lands past our tiny guest chunk window (0.5 s per armed
      // packet): re-arm 0.5 s from the new position, otherwise the release
      // test fires on the first frame and the head crawls +512 per rebind.
      if (chunk_end_ >= 0 && chunk_end_ < cursor_) {
        chunk_end_ = cursor_ + 32 * 512;
      }
      if (ima_) {
        ima_emit_pos_ = cursor_;
      }
      if (xma2_) {
        xma2_emit_pos_ = -1;  // cursor jumped: re-seek on next fill
      }
    }
    if (!ph.done && ph.owner == nullptr && (cursor_ == ph.pos || !ph.started)) {
      if (!ph.started) {
        // Head never emitted: the FIRST binder to reach the gate defines the
        // base position (mid-stream scene heads bind at pkt>0; pos=0 would
        // never match). A clone whose start_sample is BEHIND the current pos
        // (past-EOF tail head jumped by wc-sync) resets the head instead -
        // otherwise `cursor_ < ph.pos` skips it forward onto the done flag.
        if (cursor_ < ph.pos && ph.pos > 0) {
          ph.pos = cursor_;
          ph.start_pos = cursor_;
          ph.start_ns = now;
        } else {
          ph.start_pos = ph.pos == 0 ? 0 : cursor_;
          if (ph.start_ns == 0) {
            ph.start_ns = now;
          }
        }
        ph.started = true;
      }
      ph.owner = this;
      ph.last_ns = now;
      if (trace_) {
        handoff::Record("rus-tail-own", uint32_t(ctx_id_),
                        {uint64_t(ph.pos), uint64_t(cursor_), 1, uint64_t(chunk_end_),
                         uint64_t(guest_rate_), uint64_t(total_samples_), 0},
                        nullptr);
      }
      return true;
    }
    return false;  // another clone leads, or my chunk is not due yet
  }
  // Called after emitting a frame while owner.
  void PublishPlayhead() {
    if (!play_) {
      return;
    }
    PlayHead& ph = *play_;
    std::lock_guard<std::mutex> lk(ph.m);
    ph.last_ns = NowNs();
    if (ph.owner == this && cursor_ > ph.pos) {
      ph.pos = cursor_;
    }
    if (ph.owner == this && total_samples_ > 0 && cursor_ >= total_samples_) {
      ph.done = true;     // scene-tail sidecar: never replay this stream again
      ph.owner = nullptr;
      if (trace_) {
        handoff::Record("rus-tail-own", uint32_t(ctx_id_),
                        {uint64_t(ph.pos), uint64_t(cursor_), 2, uint64_t(chunk_end_),
                         uint64_t(guest_rate_), uint64_t(total_samples_), 0},
                        nullptr);
      }
    } else if (trace_ && ph.owner == this && (cursor_ >> 15) != ((cursor_ - 512) >> 15)) {
      handoff::Record("rus-tail-own", uint32_t(ctx_id_),
                      {uint64_t(ph.pos), uint64_t(cursor_), 0, uint64_t(chunk_end_),
                       uint64_t(guest_rate_), uint64_t(total_samples_), 0},
                      nullptr);
    }
  }

  // Owned (cloned) streams are freed by their owning context on rebind/reset.
  void Destroy() {
    Unregister();
    CloseXma2();
    if (file_) {
      std::fclose(file_);
      file_ = nullptr;
    }
    if (ima_file_) {
      std::fclose(ima_file_);
      ima_file_ = nullptr;
    }
    delete this;
  }

  // Fills one XMA frame of kSamplesPerFrame samples, mono, big-endian int16,
  // into raw_frame (converted to stereo by duplicating when is_stereo).
  // Advances the read cursor. Returns false when the stream must fall back.
  bool FillFrame(uint8_t* raw_frame, bool is_stereo);
  void WriteSilence(uint8_t* raw_frame, bool is_stereo);

  void Reset() { cursor_ = 0; }
  // Mirror a guest seek: bit offset into the buffer, 16384 bits per XMA packet
  // == 512 emit samples (the emit domain is packet*512 regardless of rate).
  // base_samples_ is the stream position of the armed buffer's first packet.
  int64_t base_samples_ = 0;
  void SeekPositionBits(uint64_t bit_pos) {
    cursor_ = base_samples_ + int64_t(bit_pos) / 32;  // 32 bit per sample
    if (ima_) {
      ima_emit_pos_ = cursor_;
    }
    if (xma2_) {
      xma2_emit_pos_ = -1;  // guest seek: reposition decoder on next fill
    }
  }
  uint64_t hash() const { return hash_; }
  void SetCursorSamples(int64_t s) {
    if (s >= 0) {
      base_samples_ = s;
      cursor_ = s;
    }
  }
  // Bind-time: rate the guest XMA stream plays at. For IMA blobs this also
  // fixes the PCM-path fields used by SeekPositionBits (guest rewinds).
  void SetGuestRate(int hz) {
    if (hz < 8000 || hz > 48000) {
      return;
    }
    guest_rate_ = hz;
    rate_ = hz;
    ima_emit_pos_ = cursor_;
    // XMA2: the emit->file mapping ratio changed; resync on next fill.
    if (xma2_) {
      xma2_emit_pos_ = -1;
    }
  }

  uint64_t hash_ = 0;
  std::FILE* file_ = nullptr;
  std::string path_;   // for Clone()
  bool raw_ = false;   // true = headerless s16le mono
  int64_t data_off_ = 0;  // byte offset of first PCM sample
  int64_t total_samples_ = 0;
  int channels_ = 1;
  int32_t rate_ = 32000;
  int64_t cursor_ = 0;  // sample index

  // ---- IMA mode (keys.bin v2): nibble-packed headerless IMA ADPCM ----
  // file_ stays null; ima_file_/ima_off_/ima_bytes_ address the blob.
  std::FILE* ima_file_ = nullptr;
  std::string ima_path_;
  int64_t ima_off_ = 0;
  int64_t ima_bytes_ = 0;
  int64_t ima_state_off_ = 0;  // byte offset into states.bin
  bool ima_ = false;
  // decode state (mirrors vgmstream rage_aud no-header IMA, low nibble first)
  int32_t ima_hist_ = 0;
  int ima_idx_ = 0;
  int64_t ima_decoded_ = 0;    // IMA samples consumed
  int64_t ima_emit_pos_ = 0;   // 32k-domain samples produced
  int ima_target_rate_ = 24000;
  // Rate the GUEST declared for this XMA stream (kIdToSampleRate Hz). Emit is
  // 512 samples/frame at THIS rate; blob->emit mapping = ima_target/guest.
  int guest_rate_ = 32000;
  int64_t SeekState(int64_t ima_sample);      // (re)sync decoder to sample
  bool ImaDecode(uint8_t* raw_frame, bool is_stereo);  // 512 x 32k samples

  // ---- XMA2 mode (manifest-named / hash sidecar): xma2encode RIFF file ----
  // <name>.xma: RIFF/WAVE, fmt = 18-byte WAVEFORMATEX + 34-byte
  // XMA2WAVEFORMATEX, data = N * 2048-byte blocks cut from a continuous bit
  // reservoir. Feeding one block to the vendored FFmpeg AV_CODEC_ID_XMA2
  // decoder yields exactly one frame of VARIABLE length (measured 3072..19968
  // samples, ~4163 avg for 32k voice at 0.49 B/sample). Frames straddle
  // block boundaries: a cold start emits one corrupt straddle frame, then
  // resyncs (proven bit-exact from the next block). So sample->block mapping
  // needs a cumulative-samples table built while decoding; clones share it
  // (file immutable, values canonical). Decoded s16 goes to an FIFO; Xma2Fill
  // pops 512 emit-domain samples per frame (nearest-neighbor file->guest rate
  // mapping). FillFrame runs on the guest audio thread: no per-frame heap.
  struct Xma2Table {
    std::mutex m;
    std::vector<uint32_t> cum;  // cum[p] = canonical samples before block p
  };
  std::FILE* xma2_file_ = nullptr;
  std::string xma2_path_;           // for Clone()
  int64_t xma2_data_off_ = 0;       // byte offset of the data chunk payload
  int64_t xma2_bytes_ = 0;          // data chunk size
  int64_t xma2_npkts_ = 0;          // xma2_bytes_ / 2048
  int xma2_file_rate_ = 32000;      // fmt rate (rate_ is overwritten by SetGuestRate)
  bool xma2_ = false;
  int64_t xma2_pkt_ = 0;            // next block to feed (stream is synced here)
  int64_t xma2_out_ = 0;            // canonical samples produced before block xma2_pkt_
  int64_t xma2_emit_pos_ = 0;       // emit-domain position produced (-1 = resync)
  std::vector<int16_t> xma2_fifo_;  // s16, interleaved when the file is stereo
  size_t xma2_fifo_pos_ = 0;
  uint8_t xma2_ext_[34];            // XMA2WAVEFORMATEX extradata (for Clone())
  AVCodecContext* xma2_avctx_ = nullptr;
  AVFrame* xma2_frame_ = nullptr;
  std::shared_ptr<Xma2Table> xma2_tab_;

  bool OpenXma2(const std::string& path);  // parse RIFF + open decoder; false = miss
  bool Xma2Fill(uint8_t* raw_frame, bool is_stereo);
  int64_t Xma2SeekSample(int64_t s);  // file-domain sample -> clamped position
  bool Xma2OpenDecoder();             // (re)create ctx/frame from xma2_ext_
  int64_t Xma2FeedPacket(int64_t p, bool sink);  // decoded samples, -1 = error
  bool Xma2Refill(size_t need_per_ch);
  bool Xma2RefillLocked(size_t need_per_ch);  // caller holds xma2_tab_->m
  void CloseXma2();
};

// Computes the sidecar key for a freshly-seen input buffer (first 64 bytes).
uint64_t RusHash64(const uint8_t* p, size_t n);

namespace rus_overlay {
// Sidecar lookup, negative-cached; nullptr when the feature is off/missing.
RusStream* For(uint64_t hash);

// Manifest lookup: keys.bin maps EVERY packet head of the RU voice streams to
// (stream file, packet index). On a hit the caller must seek the stream to
// packet * 512 samples. Negative results are cached too.
struct Binding {
  RusStream* stream = nullptr;
  int64_t sample_off = 0;
  bool ima_seek = false;
};
Binding Lookup(uint64_t hash);

// True (and records) only on the FIRST sighting of an unmapped hash — feeds
// rus-dub-unk diagnostics without flooding the trace.
bool ShouldLog(uint64_t hash);
}  // namespace rus_overlay

}  // namespace rex::audio
