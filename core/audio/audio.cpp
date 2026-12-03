// SFX engine implementation (miniaudio backend, Phase A3).
//
// miniaudio is a single-file public-domain audio library (core/data/
// third_party/miniaudio.h, v0.11.25). `MINIAUDIO_IMPLEMENTATION` in this
// one TU instantiates it; the bundled dr_wav decoder handles the game's
// plain PCM16 wavs. The device + its audio thread live here, so the game
// thread's play() is a couple of command pushes (thread-safe in miniaudio).
//
// The sfx directory is resolved from the app's res_root (reference/www/res
// does NOT hold the sfx — the APK's assets/sounds does):
//   1. $SF2_SFX_DIR                       (explicit override, if set)
//   2. <res_root>/sounds                  (a future res layout)
//   3. assets/sounds                      (CWD = the repo root)
//   4. ../assets/sounds                   (CWD = build/app/game/Release)
//   5. <res_root>/../../assets/sounds     (res_root reference/www/res)
// The first existing directory wins; if none exist the engine falls back
// to a generated sine beep so the events are still audible end-to-end.

#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#include "audio/audio.hpp"
#include "audio/sfx_table.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace sf2::audio {

namespace {

// One event's sample pool. The rows come from the JS `ta.WBa()` table
// (see audio/sfx_table.hpp): `files` are wav STEM names under the sfx dir,
// the game's real samples (hit1-6 = punch/weapon impacts, f_pl_/m_pl_* =
// the fighter voice/jump sets, swish* = weapon/body movement, buy = the
// menu button tick, magic_* = the spell sets, ...).
struct EventDef {
    const char* name;                // play("name")
    std::vector<const char*> files;  // candidate wav stems (round-robin)
    // [1:1] Always unity / one copy: `ta.ak(a,b)` has no volume and `Ss.play`
    // starts one output per call at the sample's own gain.
    float volume = 1.0f;             // the sample's own gain (bus applied on top)
    int voices = 1;                  // one output per call (no stacking)
};

// The bus levels JS `ta.WT` (SOUND/`cMa`) and `ta.VT` (MUSIC/`uF`) fade
// between — L1264: `$f.cMa(a?0:1)` / `$f.uF(a?0:1)`, i.e. 0 or the UNITY bus
// gain. The port used a fixed 0.7 music level; set it to the JS unity so
// unmute restores the same loudness the JS bus does.
constexpr float kMusicVolume = 1.0f;
// The beep fallback's own gain (a native stand-in; see init).
constexpr float kBeepVolume = 0.4f;
// JS `Ss.pxb` (char 1238696) -> `this.qxb=.05` (char 1236651): the default
// per-cue re-trigger suppression window, in seconds. The per-cue override
// table `rxb` (`new jd`, char 1236634) is never populated by shipped content,
// so every non-`tR` cue falls back to this `qxb` default.
constexpr double kSfxThrottleSeconds = 0.05;
// JS `Ss` bus ctor: `this.Eeb = 16; this.jGa = 2;` - the `Jy` slot bitmask
// holds 2 LOOPED slots (0..1) and 16 one-shot slots (2..17). `Ss.J7a` returns
// -1 when the pool is full and `Ss.play` then returns -1 WITHOUT starting
// anything (no stealing: `play` passes its third arg `c` as false for every
// shipped caller, and the steal branch is gated on it). The port had no pool,
// so an over-full scene restarted voices instead of dropping.
constexpr int kJsLoopSlots = 2;
constexpr int kJsOneShotSlots = 16;

// The table-driven event list (Phase 7.1): built once from sfx_table.hpp so
// the JS mapping stays in exactly one place. Stable after construction.
const std::vector<EventDef>& events() {
    static const std::vector<EventDef> kBuilt = [] {
        std::vector<EventDef> out;
        std::size_t n = 0;
        const SfxGroup* groups = sfx_groups(n);
        for (std::size_t g = 0; g < n; ++g) {
            // `ta.WBa` is name -> ONE asset id: resolve the row's wav stem.
            // A row whose stem is missing on disk has no JS-playable sample
            // (`sfx_stem_for_js` returns nullptr exactly where the JS plays
            // nothing), so it is NOT registered — `play(name)` then finds no
            // event and `played(name)` stays 0.
            const char* stem = sfx_stem_for_js(groups[g].event);
            if (stem == nullptr) continue;
            EventDef e;
            e.name = groups[g].event;
            e.files.push_back(stem);
            // [1:1] `ta.ak(a,b)` has no volume and `Ss.play` starts ONE output
            // per call at the sample's own gain: no per-cue gain table, no
            // stacked copies.
            e.volume = 1.0f;
            e.voices = 1;
            out.push_back(e);
        }
        return out;
    }();
    return kBuilt;
}

int find_event_index(const std::string& name) {
    const std::vector<EventDef>& evs = events();
    for (std::size_t i = 0; i < evs.size(); ++i) {
        if (name == evs[i].name) return static_cast<int>(i);
    }
    return -1;
}

// First existing candidate directory (see the module comment), else "".
std::string resolve_sfx_dir(const std::string& res_root) {
    const char* env = std::getenv("SF2_SFX_DIR");
    if (env != nullptr && *env != '\0' && std::filesystem::is_directory(env)) {
        return env;
    }
    const char* kCandidates[] = {
        "/sounds",
        "/../../assets/sounds",
    };
    for (const char* c : kCandidates) {
        const std::string p = res_root + c;
        if (std::filesystem::is_directory(p)) return p;
    }
    for (const char* c : {"assets/sounds", "../assets/sounds"}) {
        if (std::filesystem::is_directory(c)) return c;
    }
    return "";
}

// The music file for a JS `ta.u0` track name (L653150). The port ships the
// derived `assets/music/<track>.mp3` set; `fight38_sakura_forest` (JS id 1326)
// was MISSING from that set, so fall back to the canonical extracted bank
// `reference/www/res/audio/<lower(track)>_music.<hash>.ogg` (JS asset naming:
// `fight37_titan_epic_fight_music` for the JS `fight37_Titan_Epic_Fight`).
// miniaudio decodes mp3 + ogg natively; m4a (AAC) is not wired.
std::string resolve_music_path(const std::string& track) {
    std::error_code ec;
    const std::string mp3 = "assets/music/" + track + ".mp3";
    if (std::filesystem::exists(mp3, ec)) return mp3;
    const std::string ogg = "assets/music/" + track + ".ogg";
    if (std::filesystem::exists(ogg, ec)) return ogg;
    std::string lower;
    lower.reserve(track.size());
    for (const char c : track) {
        lower.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(c))));
    }
    const std::filesystem::path dir = "reference/www/res/audio";
    const std::string prefix = lower + "_music.";
    if (std::filesystem::is_directory(dir, ec)) {
        for (const std::filesystem::directory_entry& e :
             std::filesystem::directory_iterator(dir, ec)) {
            const std::string name = e.path().filename().string();
            if (name.rfind(prefix, 0) == 0 && e.path().extension() == ".ogg") {
                return e.path().string();
            }
        }
    }
    return mp3;  // no candidate: let the loader report the failure
}

}  // namespace

struct AudioEngine::Impl {
    ma_engine engine{};
    bool engine_ok = false;
    // Per event: one ma_sound per voice (voice v plays files[v % n]).
    std::vector<std::vector<ma_sound>> sounds;
    std::vector<int> next_voice;      // round-robin cursor per event
    std::vector<unsigned char> first_logged;  // 0/1: log once per event
    std::vector<std::uint64_t> played;        // per-event counters
    // JS `Tc.oFa` (char 1234609, initialized -1): per-cue last-play time in
    // seconds (`Ss.pxb` reads/writes `b.oFa`). -1 = never played.
    std::vector<double> last_play;
    std::uint64_t suppressed_total = 0;  // JS `Ss.pxb` true results
    // Which (event, voice) pairs were started as a LOOP (`<Sound Looped="1">`
    // -> `Ss.play(id, true)`), so the JS pool accounting can tell the 2 loop
    // slots from the 16 one-shot slots.
    std::vector<std::vector<unsigned char>> loop_flags;
    // 1 = the ma_sound was initialised. A sample that failed to load left an
    // UNINITIALISED ma_sound in the pool; the old code then played it and
    // uninitialised it at shutdown (undefined behaviour / a crash on a
    // partially loaded sfx dir).
    std::vector<std::vector<unsigned char>> loaded_flags;
    std::uint64_t dropped_total = 0;  // JS `Ss.J7a` -1 / `Ss.Hcb` true
    // [FIX headless determinism] Game-time each (event, voice) was last
    // started (-1 = never). The JS frees a voice when its output ENDS;
    // in an uncapped headless loop `ma_sound_is_playing` keeps reporting
    // "playing" for a sound that would have finished long ago at 60 Hz, so
    // the 16 one-shot slots fill up and cues are DROPPED (measured:
    // kusarigama loses snd_swish_sword2 at f=103 and snd_swish2 at f=118
    // with `covers_below`). Judge the end by the game clock + the sample
    // length instead.
    std::vector<std::vector<double>> voice_start;
    // Beep fallback (only when no real sample could be loaded).
    ma_audio_buffer beep{};
    bool beep_ok = false;
    ma_sound beep_sound{};
    bool beep_sound_ok = false;
    // Streaming music (JS `ta.Ut`): one streamed slot, looped.
    ma_sound music{};
    bool music_ok = false;
    std::string music_current;
    std::uint64_t music_plays = 0;
};

AudioEngine::AudioEngine() : impl_(new Impl()) {
    const std::size_t n = events().size();
    impl_->next_voice.assign(n, 0);
    impl_->first_logged.assign(n, 0);
    impl_->played.assign(n, 0);
    impl_->last_play.assign(n, -1.0);  // JS `Tc.oFa=-1` (char 1234609)
}

AudioEngine::~AudioEngine() {
    shutdown();
    delete impl_;
    impl_ = nullptr;
}

AudioEngine& AudioEngine::instance() {
    static AudioEngine s_engine;
    return s_engine;
}

bool AudioEngine::init(const std::string& res_root) {
    shutdown();
    if (impl_ == nullptr) return false;

    // [dev switch - player request 2026-11-29] `SF2_NO_AUDIO=1`: no device and no
    // decoded voices. The runs are SILENT and hold none of the ~200 sfx buffers
    // (memory + CPU), which is what the player asked for when he hands over a
    // build to test. Event accounting is untouched: `play()` increments
    // `played_total_`/`played[]` BEFORE the engine guard, so the audio census
    // (`[audio] shutdown: total=N ...`) and the `audio:` gates keep their numbers.
    if (std::getenv("SF2_NO_AUDIO") != nullptr) {
        std::fprintf(stdout, "[audio] SF2_NO_AUDIO=1: device disabled, voices not loaded\n");
        std::fflush(stdout);
        return true;
    }

    // The device + its audio thread (async — the game loop never blocks).
    ma_engine_config cfg = ma_engine_config_init();
    if (ma_engine_init(&cfg, &impl_->engine) != MA_SUCCESS) {
        std::fprintf(stderr,
                     "[audio] miniaudio engine init FAILED (no audio device?) — sfx "
                     "counted but silent\n");
        return false;
    }
    impl_->engine_ok = true;

    const std::string sfx_dir = resolve_sfx_dir(res_root);
    std::size_t loaded = 0;
    std::size_t total = 0;
    impl_->sounds.assign(events().size(), {});
    impl_->loop_flags.assign(events().size(), {});
    impl_->loaded_flags.assign(events().size(), {});
    for (std::size_t e = 0; e < events().size(); ++e) {
        const EventDef& ev = events()[e];
        impl_->sounds[e].resize(static_cast<std::size_t>(ev.voices));
        impl_->loop_flags[e].assign(static_cast<std::size_t>(ev.voices), 0);
        impl_->loaded_flags[e].assign(static_cast<std::size_t>(ev.voices), 0);
        for (int v = 0; v < ev.voices; ++v) {
            ++total;
            ma_sound& sound = impl_->sounds[e][static_cast<std::size_t>(v)];
            const std::string path =
                sfx_dir + "/" + ev.files[static_cast<std::size_t>(v) % ev.files.size()] +
                ".wav";
            const ma_result r = ma_sound_init_from_file(
                &impl_->engine, path.c_str(),
                MA_SOUND_FLAG_ASYNC | MA_SOUND_FLAG_NO_PITCH |
                    MA_SOUND_FLAG_NO_SPATIALIZATION,
                NULL, NULL, &sound);
            if (r == MA_SUCCESS) {
                impl_->loaded_flags[e][static_cast<std::size_t>(v)] = 1;
                ma_sound_set_volume(&sound,
                                    ev.volume * (sfx_muted_ ? 0.0f : 1.0f));
                ++loaded;
            } else {
                std::fprintf(stderr, "[audio] load failed: %s (%d)\n", path.c_str(),
                             static_cast<int>(r));
            }
        }
    }

    if (loaded == 0) {
        // No real samples (or all failed): generate an 880 Hz sine beep
        // (150 ms) and point every event at it — better than silence.
        constexpr ma_uint32 kBeepRate = 22050;
        const ma_uint32 frames = kBeepRate * 3 / 20;
        std::vector<float> pcm(static_cast<std::size_t>(frames));
        for (ma_uint32 i = 0; i < frames; ++i) {
            const float env = 1.0f - static_cast<float>(i) / static_cast<float>(frames);
            pcm[static_cast<std::size_t>(i)] =
                0.4f * std::sin(2.0f * 3.14159265358979f * 880.0f *
                                static_cast<float>(i) / static_cast<float>(kBeepRate)) *
                env;
        }
        ma_audio_buffer_config bc =
            ma_audio_buffer_config_init(ma_format_f32, 1, frames, pcm.data(), NULL);
        if (ma_audio_buffer_init(&bc, &impl_->beep) == MA_SUCCESS) {
            impl_->beep_ok = true;
            // ma_audio_buffer IS a data source in v0.11 (no `ds` member).
            if (ma_sound_init_from_data_source(
                    &impl_->engine, static_cast<ma_data_source*>(&impl_->beep),
                    MA_SOUND_FLAG_NO_PITCH | MA_SOUND_FLAG_NO_SPATIALIZATION, NULL,
                    &impl_->beep_sound) == MA_SUCCESS) {
                impl_->beep_sound_ok = true;
                ma_sound_set_volume(&impl_->beep_sound,
                                    kBeepVolume * (sfx_muted_ ? 0.0f : 1.0f));
            }
        }
        std::fprintf(stdout, "[audio] NO wav samples in '%s' — beep fallback %s\n",
                     sfx_dir.c_str(), impl_->beep_sound_ok ? "OK" : "FAILED");
    }

    std::fprintf(stdout, "[audio] init: sfx_dir='%s' samples=%zu/%zu events=%zu\n",
                 sfx_dir.c_str(), loaded, total, events().size());
    std::fflush(stdout);
    enabled_ = impl_->engine_ok;
    return impl_->engine_ok;
}

void AudioEngine::shutdown() {
    if (impl_ == nullptr) return;
    // The counters are the ONLY observable proof of the trigger wiring on a
    // machine without an audio device (the harness runs headless): print them
    // unconditionally, BEFORE the device teardown. Previously the whole block
    // sat inside `if (engine_ok)`, so a headless run printed nothing and no
    // audio gate could read a single count.
    // Only a run that actually did something reports (init() itself calls
    // shutdown() first, and that empty teardown must stay silent).
    if (impl_->engine_ok || played_total_ > 0 || impl_->music_plays > 0) {
        std::fprintf(stdout, "[audio] shutdown: total=%llu suppressed=%llu",
                     static_cast<unsigned long long>(played_total_),
                     static_cast<unsigned long long>(suppressed_total_));
        for (std::size_t e = 0; e < events().size(); ++e) {
            std::fprintf(stdout, " %s=%llu", events()[e].name,
                         static_cast<unsigned long long>(impl_->played[e]));
        }
        std::fprintf(stdout, " music=%llu dropped=%llu\n",
                     static_cast<unsigned long long>(impl_->music_plays),
                     static_cast<unsigned long long>(impl_->dropped_total));
        // Reported once: App::shutdown() and the singleton's destructor both
        // call shutdown(), and a second identical line only confuses log
        // parsers.
        played_total_ = 0;
        suppressed_total_ = 0;
        dropped_total_ = 0;
        impl_->music_plays = 0;
        impl_->dropped_total = 0;
        impl_->suppressed_total = 0;
        std::fill(impl_->played.begin(), impl_->played.end(), 0);
    }
    if (impl_->engine_ok) {
        for (std::size_t e = 0; e < impl_->sounds.size(); ++e) {
            for (std::size_t v = 0; v < impl_->sounds[e].size(); ++v) {
                if (v >= impl_->loaded_flags[e].size() ||
                    impl_->loaded_flags[e][v] == 0) {
                    continue;  // never initialised - nothing to uninit
                }
                ma_sound_uninit(&impl_->sounds[e][v]);
            }
        }
        impl_->sounds.clear();
        if (impl_->music_ok) {
            ma_sound_stop(&impl_->music);
            ma_sound_uninit(&impl_->music);
            impl_->music_ok = false;
            impl_->music_current.clear();
        }
        if (impl_->beep_sound_ok) {
            ma_sound_uninit(&impl_->beep_sound);
            impl_->beep_sound_ok = false;
        }
        if (impl_->beep_ok) {
            ma_audio_buffer_uninit(&impl_->beep);
            impl_->beep_ok = false;
        }
        ma_engine_uninit(&impl_->engine);
        impl_->engine_ok = false;
        std::fflush(stdout);
    }
    enabled_ = false;
}

namespace {

// [latency probe] Enabled by env `SF2_AUDIO_LATENCY=1`. Measurement only — it
// adds NO latency to the audio path. The trigger logs the engine clock and the
// sound's `ma_sound_get_cursor_in_pcm_frames` read cursor; the per-frame
// `latency_tick()` then reports how many 60 Hz frames pass before the device
// actually starts feeding the sound (the port-side latency the JS WebAudio
// path `ta.ak` L1264 does not add).
struct LatencyProbe {
    bool pending = false;
    ma_sound* node = nullptr;
    int ticks = 0;
    ma_uint64 t0_ms = 0;
    std::string kind;
    std::string name;
};
LatencyProbe g_latency;

bool latency_probe_enabled() {
    static const bool on = std::getenv("SF2_AUDIO_LATENCY") != nullptr;
    return on;
}

void log_latency(const ma_engine& engine, bool engine_ok, const char* kind,
                 const std::string& name, ma_sound* sound) {
    if (!latency_probe_enabled()) return;
    if (!engine_ok) {
        std::fprintf(stdout,
                     "[latency] %s '%s' engine=off (no device; unmeasurable)\n",
                     kind, name.c_str());
        std::fflush(stdout);
        return;
    }
    const ma_uint32 sr = ma_engine_get_sample_rate(&engine);
    const ma_uint64 t_ms = ma_engine_get_time_in_milliseconds(&engine);
    ma_uint64 cursor = 0;
    if (sound != nullptr) ma_sound_get_cursor_in_pcm_frames(sound, &cursor);
    const double cursor_ms =
        sr > 0 ? 1000.0 * static_cast<double>(cursor) / sr : 0.0;
    std::fprintf(stdout,
                 "[latency] TRIGGER %s '%s' engine_ms=%llu frame=%.1f "
                 "cursor=%.3f ms sr=%u\n",
                 kind, name.c_str(), static_cast<unsigned long long>(t_ms),
                 60.0 * static_cast<double>(t_ms) / 1000.0, cursor_ms, sr);
    std::fflush(stdout);
    g_latency.pending = true;
    g_latency.node = sound;
    g_latency.ticks = 0;
    g_latency.t0_ms = t_ms;
    g_latency.kind = kind;
    g_latency.name = name;
}

void latency_tick_impl(const ma_engine& engine, bool engine_ok) {
    if (!g_latency.pending) return;
    if (!engine_ok) {
        g_latency.pending = false;
        return;
    }
    ++g_latency.ticks;
    const ma_uint32 sr = ma_engine_get_sample_rate(&engine);
    ma_uint64 cursor = 0;
    if (g_latency.node != nullptr) {
        ma_sound_get_cursor_in_pcm_frames(g_latency.node, &cursor);
    }
    const ma_uint64 now = ma_engine_get_time_in_milliseconds(&engine);
    const double cursor_ms =
        sr > 0 ? 1000.0 * static_cast<double>(cursor) / sr : 0.0;
    const double elapsed = static_cast<double>(now - g_latency.t0_ms);
    if (cursor > 0 || g_latency.ticks >= 30) {
        std::fprintf(stdout,
                     "[latency] FEED %s '%s' after %d polls (%.1f ms) "
                     "cursor=%.3f ms\n",
                     g_latency.kind.c_str(), g_latency.name.c_str(),
                     g_latency.ticks, elapsed, cursor_ms);
        std::fflush(stdout);
        g_latency.pending = false;
        return;
    }
    std::fprintf(stdout, "[latency]   poll +%d cursor=%.3f ms\n",
                 g_latency.ticks, cursor_ms);
    std::fflush(stdout);
}

}  // namespace

// [FIX headless determinism] The `Ss.pxb` throttle clock (see the header).
void AudioEngine::set_game_clock(double seconds) { game_clock_ = seconds; }

// Called once per presented frame by the game loop (main.cpp driver tick).
void AudioEngine::latency_tick() {
    if (impl_ == nullptr) return;
    latency_tick_impl(impl_->engine, enabled_ && impl_->engine_ok);
}

void AudioEngine::play(const std::string& event, bool loop) {
    // [latency probe] poll the pending trigger so the feed point is measured
    // from the audio events themselves (no app-loop hook required).
    if (impl_ != nullptr && latency_probe_enabled()) {
        latency_tick_impl(impl_->engine, enabled_ && impl_->engine_ok);
    }
    ++played_total_;
    const int e = find_event_index(event);
    if (e < 0) return;
    const EventDef& ev = events()[static_cast<std::size_t>(e)];
    ++impl_->played[static_cast<std::size_t>(e)];

    if (!enabled_ || !impl_->engine_ok) {
        // [latency probe] the off-device path still reports the (unmeasurable)
        // trigger for the FIRST play of each event.
        if (impl_->first_logged[static_cast<std::size_t>(e)] == 0) {
            impl_->first_logged[static_cast<std::size_t>(e)] = 1;
            log_latency(impl_->engine, false, "sfx", event, nullptr);
        }
        return;
    }

    // JS `Ss.pxb` (char 1238696), called from `Ss.O6a` (char 1238636) BEFORE
    // the voice start: a non-`tR` cue re-triggered within `rxb.v[id] || qxb`
    // seconds (`qxb=0.05`, char 1236651) is suppressed (`return!0`), and `O6a`
    // then returns -1 without playing. The engine-on guard above mirrors
    // `O6a`'s `La.context==null` early-out, which sits BEFORE the `pxb` call,
    // so a dead engine neither throttles nor stamps `oFa`. `rxb` is never
    // populated by shipped content, so the window is always the default.
    if (!loop) {  // JS O6a (1238636): if(b)c=true; - a LOOPED cue skips pxb
        const double now = game_clock_;  // JS `J.now()` -> the game clock
        const double last = impl_->last_play[static_cast<std::size_t>(e)];
        if (last >= 0.0 && now - last < kSfxThrottleSeconds) {
            ++suppressed_total_;      // JS `pxb` true -> `O6a` returns -1
            ++impl_->suppressed_total;
            return;
        }
        impl_->last_play[static_cast<std::size_t>(e)] = now;  // `b.oFa=c`
    }

    // JS `Ss.J7a` (the `Ss` bus slot allocator): 2 looped slots + 16
    // one-shot slots allocated from the `Jy` bitmask; a full pool returns -1
    // and `Ss.play` returns -1 without starting the voice. Slots are freed in
    // `Ss.rhb` when the output ends, so "busy" here is "the sound is still
    // playing". (The JS loop de-dupe `Hcb` is dead for cue ids — see below.)
    // [FIX headless determinism] Game-time end check (see `voice_start`).
    auto voice_busy = [&](std::size_t e2, std::size_t v2) {
        ma_sound* snd = &impl_->sounds[e2][v2];
        if (!ma_sound_is_playing(snd)) return false;
        if (e2 < impl_->voice_start.size() &&
            v2 < impl_->voice_start[e2].size()) {
            const double st = impl_->voice_start[e2][v2];
            if (st >= 0.0) {
                float len = 0.0f;
                if (ma_sound_get_length_in_seconds(snd, &len) == MA_SUCCESS &&
                    len > 0.0f && game_clock_ - st >= static_cast<double>(len)) {
                    return false;   // finished in GAME time
                }
            }
        }
        return true;
    };
    {
        int loop_playing = 0;
        int oneshot_playing = 0;
        for (std::size_t e2 = 0; e2 < impl_->sounds.size(); ++e2) {
            const std::vector<ma_sound>& pool = impl_->sounds[e2];
            for (std::size_t v2 = 0; v2 < pool.size(); ++v2) {
                if (v2 >= impl_->loaded_flags[e2].size() ||
                    impl_->loaded_flags[e2][v2] == 0) {
                    continue;  // never initialised: not a live voice
                }
                if (!voice_busy(e2, v2)) continue;
                const bool is_loop =
                    v2 < impl_->loop_flags[e2].size() && impl_->loop_flags[e2][v2] != 0;
                if (is_loop) {
                    ++loop_playing;
                } else {
                    ++oneshot_playing;
                }
            }
        }
        const bool over_pool =
            loop ? (loop_playing >= kJsLoopSlots)   // `J7a(tR=true)` only
                 : (oneshot_playing >= kJsOneShotSlots);
        // [1:1] JS `Ss.O6a`'s loop de-dupe (`b && this.Hcb(a)`) is DEAD for cue
        // ids: `Hcb` (L77453-57) matches `a == (a < 4096 ? b.audio.id : b.id)`
        // with `a` = a `ta.WBa` asset id (65535-65703), so it always compares
        // against the INSTANCE id (`nfb = 4096`, L77417) and never matches. A
        // re-triggered loop therefore starts a SECOND copy (slot 1); only a
        // third one is refused. The old `same_loop_playing` drop was invented.
        if (over_pool) {
            ++dropped_total_;             // JS `Ss.play` returned -1
            ++impl_->dropped_total;
            // [probe, authorised] `SF2_TRACE_AUDIO_DROP=1`: which cue was
            // dropped and how busy the pool was — separates the real-time
            // voice-pool check from a dispatch difference.
            if (std::getenv("SF2_TRACE_AUDIO_DROP") != nullptr) {
                std::fprintf(stdout,
                             "[adrop] %s loop=%d oneshot=%d loops=%d clock=%.3f\n",
                             event.c_str(), loop ? 1 : 0, oneshot_playing,
                             loop_playing, game_clock_);
                std::fflush(stdout);
            }
            return;
        }
    }

    // [audio trace] Record the STARTED voice (mirrors the JS hook's
    // `Ss.play` return != -1 filter): the name + loop flag land in the
    // per-frame buffer the fight state harness drains (drain_frame_plays).
    frame_plays_.emplace_back(event, loop ? 1 : 0);

    // One output per call (`Ss.play` starts a single output at the sample's own
    // gain; `voices` is 1). The slot cursor stays 0.
    const int v = impl_->next_voice[static_cast<std::size_t>(e)];
    impl_->next_voice[static_cast<std::size_t>(e)] =
        (v + 1) % (ev.voices > 0 ? ev.voices : 1);
    if (impl_->voice_start.size() <= static_cast<std::size_t>(e)) {
        impl_->voice_start.resize(static_cast<std::size_t>(e) + 1);
    }
    if (impl_->voice_start[static_cast<std::size_t>(e)].size() <=
        static_cast<std::size_t>(v)) {
        impl_->voice_start[static_cast<std::size_t>(e)].resize(
            static_cast<std::size_t>(v) + 1, -1.0);
    }
    impl_->voice_start[static_cast<std::size_t>(e)]
                       [static_cast<std::size_t>(v)] = game_clock_;

    ma_sound* sound = nullptr;
    std::vector<ma_sound>& own_pool = impl_->sounds[static_cast<std::size_t>(e)];
    const std::vector<unsigned char>& own_loaded =
        impl_->loaded_flags[static_cast<std::size_t>(e)];
    if (static_cast<std::size_t>(v) < own_pool.size() &&
        static_cast<std::size_t>(v) < own_loaded.size() &&
        own_loaded[static_cast<std::size_t>(v)] != 0) {
        sound = &own_pool[static_cast<std::size_t>(v)];
    } else if (impl_->beep_sound_ok) {
        sound = &impl_->beep_sound;
    }
    if (sound == nullptr) return;

    // Apply the SFX bus gain per sound (JS `cMa`/`ta.$D`, L1264) so a SOUND
    // mute never touches the engine master (which would also silence music).
    const float sfx_gain = sfx_muted_ ? 0.0f : 1.0f;
    if (sound == &impl_->beep_sound) {
        ma_sound_set_volume(sound, kBeepVolume * sfx_gain);
    } else {
        ma_sound_set_volume(sound, ev.volume * sfx_gain);
    }

    if (static_cast<std::size_t>(v) < impl_->loop_flags[static_cast<std::size_t>(e)].size()) {
        impl_->loop_flags[static_cast<std::size_t>(e)][static_cast<std::size_t>(v)] =
            loop ? 1 : 0;
    }

    // Restart the clip (miniaudio: stop + rewind + start; thread-safe —
    // the engine thread picks the commands up asynchronously). `loop` is the
    // JS `ta.ak(a, looped)` L1264 flag from `<Sound Looped="1">` (`fm.ceb`);
    // a looped voice repeats until `stop()` (`ta.Jwb`) or the next call to
    // this voice resets it (every non-looped caller passes false).
    ma_sound_set_looping(sound, loop ? MA_TRUE : MA_FALSE);
    ma_sound_stop(sound);
    ma_sound_seek_to_pcm_frame(sound, 0);
    ma_sound_start(sound);

    // Log each event once — the headless "audio::enqueue did not crash and
    // the counter moved" proof.
    if (impl_->first_logged[static_cast<std::size_t>(e)] == 0) {
        impl_->first_logged[static_cast<std::size_t>(e)] = 1;
        const std::size_t fi =
            static_cast<std::size_t>(v) % ev.files.size();
        std::fprintf(stdout, "[audio] play '%s' (voice %d -> %s.wav)\n", ev.name, v,
                     ev.files[fi]);
        log_latency(impl_->engine, impl_->engine_ok, "sfx", event, sound);
        std::fflush(stdout);
    }
}

std::uint64_t AudioEngine::played(const std::string& event) const {
    const int e = find_event_index(event);
    if (e < 0 || impl_ == nullptr) return 0;
    return impl_->played[static_cast<std::size_t>(e)];
}

// [audio trace] Drain + clear the per-frame play/stop buffers.
std::vector<std::pair<std::string, int>> AudioEngine::drain_frame_plays() {
    std::vector<std::pair<std::string, int>> out;
    out.swap(frame_plays_);
    return out;
}

std::vector<std::string> AudioEngine::drain_frame_stops() {
    std::vector<std::string> out;
    out.swap(frame_stops_);
    return out;
}

// JS `ta.Jwb(a)` (L1264): `a=ta.WBa(a); a!=null && L.K.$f.stop(a)`. `WBa`
// resolves the event name to the ONE playing source; a miss stops nothing.
// Native: stop + rewind every voice of the event (the port has no
// per-instance handle, so a stop clears the whole pool — the JS `$f.stop`
// stops the single active source per name).
void AudioEngine::stop(const std::string& event) {
    const int e = find_event_index(event);
    if (e < 0 || impl_ == nullptr) return;
    frame_stops_.push_back(event);  // [audio trace] JS `Ss.stop` hook mirror
    std::fprintf(stdout, "[audio] stop '%s'\n", event.c_str());
    std::fflush(stdout);
    if (!enabled_ || !impl_->engine_ok) return;  // headless: logged only
    for (ma_sound& s : impl_->sounds[static_cast<std::size_t>(e)]) {
        ma_sound_stop(&s);
        ma_sound_seek_to_pcm_frame(&s, 0);
    }
    for (unsigned char& f : impl_->loop_flags[static_cast<std::size_t>(e)]) f = 0;
}

void AudioEngine::play_music(const std::string& track, bool loop) {
    if (impl_ == nullptr || track.empty()) return;
    if (latency_probe_enabled()) {
        latency_tick_impl(impl_->engine, enabled_ && impl_->engine_ok);
    }
    ++impl_->music_plays;
    // JS `ta.Ut(a,b)` (L1264) is `ta.Zla()` (stop the previous, clear `yP`)
    // then `$f.play(id,b)` — ALWAYS a stop-then-start, even for the same name
    // (the play-once guard `lb.rJ` is what suppresses the repeat, not the
    // player). The old same-track early return made the fight-start
    // `ta.Ut(this.Da.tp)` (L2008) a no-op on a repeated track.
    std::fprintf(stdout, "[music] play '%s'%s\n", track.c_str(),
                 loop ? "" : " (once)");
    std::fflush(stdout);
    if (!impl_->engine_ok) {
        log_latency(impl_->engine, false, "music", track, nullptr);
        return;  // counted + logged, silent headless
    }
    if (impl_->music_ok) {
        ma_sound_stop(&impl_->music);
        ma_sound_uninit(&impl_->music);
        impl_->music_ok = false;
    }
    const std::string path = resolve_music_path(track);
    const ma_result r = ma_sound_init_from_file(
        &impl_->engine, path.c_str(),
        MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_ASYNC | MA_SOUND_FLAG_NO_PITCH |
            MA_SOUND_FLAG_NO_SPATIALIZATION,
        NULL, NULL, &impl_->music);
    if (r != MA_SUCCESS) {
        std::fprintf(stderr, "[music] load failed: %s (%d)\n", path.c_str(),
                     static_cast<int>(r));
        return;
    }
    impl_->music_ok = true;
    impl_->music_current = track;
    ma_sound_set_volume(&impl_->music, music_bus_gain() * kMusicVolume);
    ma_sound_set_looping(&impl_->music, loop ? MA_TRUE : MA_FALSE);
    ma_sound_start(&impl_->music);
    log_latency(impl_->engine, impl_->engine_ok, "music", track, &impl_->music);
}

// JS `lb.OS(a,b)` (L1276): `b==null&&(b=!0); a==null&&(a="menu");
// lb.rJ||(lb.rJ=!0,ta.Ut(a,b))`. The guard makes the menu track survive
// Map/Shop/Profile/Dojo hops and only restart after a fight/act cleared it.
void AudioEngine::play_music_once(const std::string& track, bool loop) {
    if (music_guard_) return;
    music_guard_ = true;
    play_music(track, loop);
}

// JS `ta.VT(a)` (L1264): `L.K.$f.uF(a?0:1); ta.ZD=a` — the MUSIC bus. `uF` is
// the bus a `tR` voice routes to (`cy.play` L1240813, `tR` = music per L29718).
// `lb.Lz()` (L1276) reads `ta.ZD`. It is a BUS volume, not a stop: unmuting
// resumes the still-playing track.
void AudioEngine::set_music_muted(bool muted) {
    music_muted_ = muted;
    if (impl_ != nullptr && impl_->music_ok) {
        ma_sound_set_volume(&impl_->music, music_bus_gain() * kMusicVolume);
    }
    std::fprintf(stdout, "[music] mute %s\n", muted ? "ON" : "OFF");
    std::fflush(stdout);
}

// JS `lb.GMa(a)` (L1276) = `L.K.$f.uF(a)`: the MUSIC bus gain written every frame
// by `Rd.aa` step 0 (`GMa(1-a)`) and restored by `Rd.Ut` (`GMa(1)`). Fractional,
// unlike the boolean mute/duck terms, and composed with them.
void AudioEngine::set_music_gain(float gain) {
    if (gain < 0.0f) gain = 0.0f;
    if (gain > 1.0f) gain = 1.0f;
    const bool was_audible = music_gain_ >= 0.5f;
    music_gain_ = gain;
    if (impl_ != nullptr && impl_->music_ok) {
        ma_sound_set_volume(&impl_->music, music_bus_gain() * kMusicVolume);
    }
    // One line at each crossing of the 0.5 midpoint, not per frame.
    if ((gain >= 0.5f) != was_audible) {
        std::fprintf(stdout, "[music] gain %.2f\n", static_cast<double>(gain));
        std::fflush(stdout);
    }
    // [probe, authorised] `SF2_TRACE_ACT_GAIN=1`: the `Rd` step-0 ramp, sampled
    // every 12 calls (0.2 s at 60 Hz), so the fade can be read from a log.
    if (std::getenv("SF2_TRACE_ACT_GAIN") != nullptr) {
        static int n = 0;
        if (n++ % 12 == 0) {
            std::fprintf(stdout, "[musicgain] %.3f\n", static_cast<double>(gain));
            std::fflush(stdout);
        }
    }
}

// JS `L.K.$f.uF(0)` / `uF(1)` (L2065-2067): the pause dialog `Dr` writes the
// MUSIC bus gain directly — `0` in its ctor (dialog open) and `1` in `B()`/
// `resume()` (dialog closed). The track keeps its position (a bus mute, never a
// `ta.Zla()` stop), so resuming the round restores the still-running battle
// track. Composed with `music_muted_` (see `music_bus_gain`).
void AudioEngine::set_music_ducked(bool ducked) {
    music_ducked_ = ducked;
    if (impl_ != nullptr && impl_->music_ok) {
        ma_sound_set_volume(&impl_->music, music_bus_gain() * kMusicVolume);
    }
    std::fprintf(stdout, "[music] duck %s\n", ducked ? "ON" : "OFF");
    std::fflush(stdout);
}

// JS `ta.WT(a)` (L1264): `L.K.$f.cMa(a?0:1); ta.$D=a` — the SOUND/SFX bus.
// `lb.Mz()` (L1276) reads `ta.$D`; `Rd.end` (L2096) gates on it too. The bus
// gain is applied PER SOUND (never `ma_engine_set_volume`, which is the shared
// master and would mute the music bus as well — JS keeps `cMa`/`uF` separate,
// L1240811).
void AudioEngine::set_sfx_muted(bool muted) {
    sfx_muted_ = muted;
    if (impl_ != nullptr && impl_->engine_ok) {
        const float gain = muted ? 0.0f : 1.0f;
        for (std::size_t e = 0; e < impl_->sounds.size(); ++e) {
            const float v = events()[e].volume * gain;
            for (ma_sound& s : impl_->sounds[e]) ma_sound_set_volume(&s, v);
        }
        if (impl_->beep_sound_ok) {
            ma_sound_set_volume(&impl_->beep_sound, kBeepVolume * gain);
        }
    }
    std::fprintf(stdout, "[audio] sfx mute %s (bus gain %.0f)\n",
                 muted ? "ON" : "OFF", muted ? 0.0f : 1.0f);
    std::fflush(stdout);
}

// The engine MASTER volume; JS `s0` (L1240812). -1 when no device runs.
float AudioEngine::master_gain() const {
    if (impl_ == nullptr || !impl_->engine_ok) return -1.0f;
    return ma_engine_get_volume(&impl_->engine);
}

void AudioEngine::stop_music() {
    if (impl_ == nullptr) return;
    if (impl_->music_ok) {
        ma_sound_stop(&impl_->music);
        ma_sound_uninit(&impl_->music);
        impl_->music_ok = false;
        impl_->music_current.clear();
        std::fprintf(stdout, "[music] stop\n");
        std::fflush(stdout);
    }
}

std::string AudioEngine::music_track() const {
    if (impl_ == nullptr) return {};
    return impl_->music_ok ? impl_->music_current : std::string();
}

std::uint64_t AudioEngine::music_plays() const {
    if (impl_ == nullptr) return 0;
    return impl_->music_plays;
}

}  // namespace sf2::audio