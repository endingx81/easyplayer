// cohere-cli: EasyPlayer helper for Cohere Transcribe 2 (2B) via
// transcribe.cpp. Ships in the cohere\ subfolder with its own
// transcribe.dll + ggml*.dll so its ggml build never collides with
// whisper.cpp's same-named DLLs beside EasyPlayer.exe.
//
//   cohere-cli --list-devices
//   cohere-cli --model <gguf> --wav <16k mono wav> --srt <out.srt>
//              --lang <code|auto> --device <auto|gpu|cpu>
//              [--vad <ggml-silero-*.bin>]
//
// Machine-readable lines on stdout (other ggml logs pass through):
//   EP_DEVICE vulkan=<idx|-1> type=<0 cpu|1 gpu|2 igpu> desc=<name>
//   EP_USED_DEVICE <description> (<kind>)
//   EP_VAD_SEGMENTS <n>
//   EP_DETECTED_LANG <code>
//   EP_PROGRESS <done_chunks> <total_chunks> <end_ms>
//   EP_CUES <n>
// Exit: 0 ok (srt written, may be empty when VAD found no speech),
//       3 language needs whisper fallback (EP_FALLBACK_LANG <code>),
//       1 error.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>
#include "transcribe.h"
#include "transcribe_vad.h"
#include "transcribe_langid.h"

static std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(),
                                nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n,
                        nullptr, nullptr);
    return s;
}
static bool IsCohereLang(const std::string& c) {
    static const char* k[] = {"ar","de","el","en","es","fr","it","ja",
                              "ko","nl","pl","pt","vi","zh"};
    for (auto x : k) if (c == x) return true;
    return false;
}
struct DevInfo {
    transcribe_device_t handle = nullptr;
    int vulkanIndex = -1;
    int type = 0;
    std::string kind, desc;
};
static std::vector<DevInfo> ListDevices() {
    std::vector<DevInfo> out;
    int vk = 0;
    int n = transcribe_device_count();
    for (int i = 0; i < n; i++) {
        transcribe_device_t h = transcribe_device_get(i);
        if (!h) continue;
        transcribe_device_info info;
        transcribe_device_info_init(&info);
        if (transcribe_device_get_info(h, &info) != TRANSCRIBE_OK) continue;
        DevInfo d;
        d.handle = h;
        d.type = (int)info.device_type;
        d.kind = info.kind ? info.kind : "";
        d.desc = info.description ? info.description
                 : (info.name ? info.name : "");
        if (d.kind == "vulkan") d.vulkanIndex = vk++;
        out.push_back(d);
    }
    return out;
}
static void PrintDevices(const std::vector<DevInfo>& devs) {
    for (auto& d : devs)
        printf("EP_DEVICE vulkan=%d type=%d kind=%s desc=%s\n",
               d.vulkanIndex, d.type, d.kind.c_str(), d.desc.c_str());
    fflush(stdout);
}
// Discrete GPU first, then integrated, then CPU. nullptr = CPU/auto.
static const DevInfo* PickGpu(const std::vector<DevInfo>& devs) {
    for (auto& d : devs)
        if (d.type == TRANSCRIBE_DEVICE_TYPE_GPU) return &d;
    for (auto& d : devs)
        if (d.type == TRANSCRIBE_DEVICE_TYPE_IGPU) return &d;
    return nullptr;
}
static bool ReadWav16kMono(const std::wstring& path,
                           std::vector<int16_t>& pcm) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return false;
    _fseeki64(f, 0, SEEK_END);
    long long size = _ftelli64(f);  // ftell is 32-bit on Windows
    _fseeki64(f, 0, SEEK_SET);
    if (size <= 0) { fclose(f); return false; }
    std::vector<unsigned char> buf;
    try {
        buf.resize((size_t)size);
    } catch (...) {
        fclose(f);
        return false;
    }
    if (fread(buf.data(), 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        return false;
    }
    fclose(f);
    size_t off = 12;
    while (off + 8 <= buf.size()) {
        uint32_t sz;
        memcpy(&sz, &buf[off + 4], 4);
        if (memcmp(&buf[off], "data", 4) == 0) {
            size_t avail = buf.size() - (off + 8);
            size_t bytes = std::min<size_t>(sz, avail);
            pcm.resize(bytes / 2);
            memcpy(pcm.data(), &buf[off + 8], pcm.size() * 2);
            return !pcm.empty();
        }
        off += 8 + sz + (sz & 1);
    }
    return false;
}
static std::vector<float> ToFloat(const std::vector<int16_t>& pcm,
                                  int64_t begin, int64_t end) {
    begin = std::max<int64_t>(0, begin);
    end = std::min<int64_t>((int64_t)pcm.size(), end);
    std::vector<float> out;
    if (end <= begin) return out;
    out.resize((size_t)(end - begin));
    for (int64_t i = begin; i < end; i++)
        out[(size_t)(i - begin)] = pcm[(size_t)i] / 32768.0f;
    return out;
}
struct Span { int64_t begin, end; };  // samples
// Silero VAD (whisper.cpp ggml bin loads in transcribe.cpp) in
// 10-minute windows; segments merged across <0.7s gaps, chunks capped
// at 30s, padded 0.2s. Empty result = no speech (no hallucination).
static bool VadChunks(const std::wstring& vadPath,
                      const std::vector<int16_t>& pcm,
                      std::vector<Span>& chunks, int& segCount) {
    segCount = 0;
    transcribe_model_load_params lp;
    transcribe_model_load_params_init(&lp);
    lp.backend = TRANSCRIBE_BACKEND_CPU;
    transcribe_model* model = nullptr;
    std::string path = WideToUtf8(vadPath);
    if (transcribe_model_load_file(path.c_str(), &lp, &model) !=
            TRANSCRIBE_OK || !model)
        return false;
    transcribe_vad_session* sess = nullptr;
    bool ok = transcribe_vad_session_init(model, nullptr, &sess) ==
                  TRANSCRIBE_OK && sess;
    std::vector<Span> segs;
    if (ok) {
        const int64_t kWin = 16000LL * 600;
        for (int64_t base = 0; base < (int64_t)pcm.size() && ok;
             base += kWin) {
            auto win = ToFloat(pcm, base, base + kWin);
            transcribe_vad_params vp;
            transcribe_vad_params_init(&vp);
            vp.threshold = 0.5;
            vp.min_speech_ms = 250;
            vp.min_silence_ms = 100;
            vp.speech_pad_ms = 30;
            vp.max_speech_ms = 30000;
            if (transcribe_vad_run(sess, win.data(), (int)win.size(),
                                   &vp) != TRANSCRIBE_OK) {
                ok = false;
                break;
            }
            transcribe_vad_result res;
            transcribe_vad_result_init(&res);
            transcribe_vad_get_result(sess, &res);
            for (int i = 0; i < res.n_segments; i++) {
                transcribe_vad_segment s;
                transcribe_vad_segment_init(&s);
                if (transcribe_vad_get_segment(sess, i, &s) ==
                    TRANSCRIBE_OK)
                    segs.push_back({base + s.start_sample,
                                    base + s.end_sample});
            }
        }
    }
    if (sess) transcribe_vad_session_free(sess);
    transcribe_model_free(model);
    if (!ok) return false;
    segCount = (int)segs.size();
    const int64_t kGap = 16000 * 7 / 10, kMax = 16000 * 30,
                  kPad = 16000 / 5;
    for (auto& s : segs) {
        if (!chunks.empty() && s.begin - chunks.back().end <= kGap &&
            s.end - chunks.back().begin <= kMax) {
            chunks.back().end = s.end;
        } else {
            chunks.push_back(s);
        }
    }
    for (auto& c : chunks) {
        c.begin = std::max<int64_t>(0, c.begin - kPad);
        c.end = std::min<int64_t>((int64_t)pcm.size(), c.end + kPad);
    }
    return true;
}
// Script-based language guess from a transcript (auto mode when the
// model has no LANGID role): unambiguous scripts only.
static std::string ScriptLang(const std::string& utf8) {
    int hangul = 0, kana = 0, han = 0, arabic = 0, greek = 0, latin = 0;
    for (size_t i = 0; i < utf8.size();) {
        unsigned char c = utf8[i];
        uint32_t cp = c;
        int len = 1;
        if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; len = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; len = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; len = 4; }
        for (int j = 1; j < len && i + j < utf8.size(); j++)
            cp = (cp << 6) | (utf8[i + j] & 0x3F);
        i += len;
        if (cp >= 0xAC00 && cp <= 0xD7A3) hangul++;
        else if ((cp >= 0x3040 && cp <= 0x30FF)) kana++;
        else if (cp >= 0x4E00 && cp <= 0x9FFF) han++;
        else if (cp >= 0x0600 && cp <= 0x06FF) arabic++;
        else if (cp >= 0x0370 && cp <= 0x03FF) greek++;
        else if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
                 (cp >= 0x00C0 && cp <= 0x024F) ||
                 (cp >= 0x1E00 && cp <= 0x1EFF)) latin++;
    }
    if (hangul > 0 && hangul >= kana && hangul >= han) return "ko";
    if (kana > 0) return "ja";
    if (han > 0 && han > latin) return "zh";
    if (arabic > 0 && arabic > latin) return "ar";
    if (greek > 0 && greek > latin) return "el";
    return "";
}
struct Word { int64_t t0, t1; std::string text; };
static bool EndsSentence(const std::string& t) {
    if (t.empty()) return false;
    char c = t.back();
    if (c == '.' || c == '!' || c == '?' || c == '~') return true;
    // 。 ！ ？ …
    return t.size() >= 3 &&
           (t.compare(t.size() - 3, 3, "\xE3\x80\x82") == 0 ||
            t.compare(t.size() - 3, 3, "\xEF\xBC\x81") == 0 ||
            t.compare(t.size() - 3, 3, "\xEF\xBC\x9F") == 0);
}
static size_t Utf8Len(const std::string& s) {
    size_t n = 0;
    for (unsigned char c : s) if ((c & 0xC0) != 0x80) n++;
    return n;
}
static std::string SrtTime(int64_t ms) {
    if (ms < 0) ms = 0;
    char b[32];
    snprintf(b, sizeof b, "%02lld:%02lld:%02lld,%03lld",
             (long long)(ms / 3600000), (long long)((ms / 60000) % 60),
             (long long)((ms / 1000) % 60), (long long)(ms % 1000));
    return b;
}
int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    std::wstring modelPath, wavPath, srtPath, vadPath;
    std::string lang = "auto", device = "auto";
    bool listDevices = false;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto next = [&]() -> std::wstring {
            return i + 1 < argc ? argv[++i] : L"";
        };
        if (a == L"--list-devices") listDevices = true;
        else if (a == L"--model") modelPath = next();
        else if (a == L"--wav") wavPath = next();
        else if (a == L"--srt") srtPath = next();
        else if (a == L"--vad") vadPath = next();
        else if (a == L"--lang") lang = WideToUtf8(next());
        else if (a == L"--device") device = WideToUtf8(next());
    }
    transcribe_status st = transcribe_init_backends_default();
    if (st != TRANSCRIBE_OK) {
        printf("EP_ERROR init_backends %s\n",
               transcribe_status_string(st));
        return 1;
    }
    auto devs = ListDevices();
    PrintDevices(devs);
    if (listDevices) return 0;
    if (modelPath.empty() || wavPath.empty() || srtPath.empty()) {
        printf("EP_ERROR missing --model/--wav/--srt\n");
        return 1;
    }
    std::vector<int16_t> pcm;
    if (!ReadWav16kMono(wavPath, pcm)) {
        printf("EP_ERROR cannot read wav\n");
        return 1;
    }
    // VAD chunking first: silence/music never reaches the ASR model.
    std::vector<Span> chunks;
    int vadSegs = -1;
    if (!vadPath.empty() && VadChunks(vadPath, pcm, chunks, vadSegs)) {
        printf("EP_VAD_SEGMENTS %d\n", vadSegs);
        fflush(stdout);
        if (chunks.empty()) {
            FILE* f = nullptr;
            if (_wfopen_s(&f, srtPath.c_str(), L"wb") != 0 || !f) {
                printf("EP_ERROR cannot write srt\n");
                return 1;
            }
            fclose(f);
            printf("EP_CUES 0\n");
            return 0;
        }
    } else {
        printf("EP_VAD_SEGMENTS -1\n");
        fflush(stdout);
        const int64_t kMax = 16000 * 30;
        for (int64_t b = 0; b < (int64_t)pcm.size(); b += kMax)
            chunks.push_back({b, std::min<int64_t>(
                                     (int64_t)pcm.size(), b + kMax)});
    }
    // Load ASR model on the discrete GPU when allowed.
    const DevInfo* gpu = device == "cpu" ? nullptr : PickGpu(devs);
    transcribe_model_load_params lp;
    transcribe_model_load_params_init(&lp);
    if (gpu) {
        lp.backend = TRANSCRIBE_BACKEND_AUTO;
        lp.device = gpu->handle;
    } else {
        lp.backend = TRANSCRIBE_BACKEND_CPU;
    }
    transcribe_model* model = nullptr;
    std::string mp = WideToUtf8(modelPath);
    st = transcribe_model_load_file(mp.c_str(), &lp, &model);
    if ((st != TRANSCRIBE_OK || !model) && gpu) {
        printf("EP_GPU_LOAD_FAILED %s, retrying CPU\n",
               transcribe_status_string(st));
        fflush(stdout);
        gpu = nullptr;
        lp.backend = TRANSCRIBE_BACKEND_CPU;
        lp.device = nullptr;
        st = transcribe_model_load_file(mp.c_str(), &lp, &model);
    }
    if (st != TRANSCRIBE_OK || !model) {
        printf("EP_ERROR model load %s\n", transcribe_status_string(st));
        return 1;
    }
    {
        std::string desc = "CPU", kind = "cpu";
        transcribe_device_t md = transcribe_model_device(model);
        if (md) {
            transcribe_device_info info;
            transcribe_device_info_init(&info);
            if (transcribe_device_get_info(md, &info) == TRANSCRIBE_OK) {
                if (info.description) desc = info.description;
                if (info.kind) kind = info.kind;
            }
        }
        printf("EP_USED_DEVICE %s (%s)\n", desc.c_str(), kind.c_str());
        fflush(stdout);
    }
    transcribe_session* sess = nullptr;
    st = transcribe_session_init(model, nullptr, &sess);
    if (st != TRANSCRIBE_OK || !sess) {
        printf("EP_ERROR session %s\n", transcribe_status_string(st));
        transcribe_model_free(model);
        return 1;
    }
    auto runChunk = [&](const Span& c, const char* runLang,
                        std::vector<Word>& words, std::string& text,
                        std::string& detected) -> bool {
        auto audio = ToFloat(pcm, c.begin, c.end);
        transcribe_run_params rp;
        transcribe_run_params_init(&rp);
        rp.timestamps = TRANSCRIBE_TIMESTAMPS_WORD;
        rp.language = runLang;
        transcribe_status rs =
            transcribe_run(sess, audio.data(), (int)audio.size(), &rp);
        if (rs != TRANSCRIBE_OK) {
            printf("EP_CHUNK_ERROR %s\n", transcribe_status_string(rs));
            fflush(stdout);
            return false;
        }
        text = transcribe_full_text(sess) ? transcribe_full_text(sess)
                                          : "";
        detected = transcribe_detected_language(sess)
                       ? transcribe_detected_language(sess) : "";
        words.clear();
        int64_t offMs = c.begin * 1000 / 16000;
        int nw = transcribe_n_words(sess);
        for (int i = 0; i < nw; i++) {
            transcribe_word w;
            transcribe_word_init(&w);
            if (transcribe_get_word(sess, i, &w) != TRANSCRIBE_OK ||
                !w.text || !w.text[0])
                continue;
            words.push_back({offMs + w.t0_ms, offMs + w.t1_ms, w.text});
        }
        return true;
    };
    // Resolve the language: explicit must be one of the 14 (main
    // already falls back to whisper otherwise); auto is detected on
    // the first speech chunk, then every chunk runs with the language
    // specified (auto word timestamps collapse, measured 2026-12-25).
    std::string useLang = lang;
    if (lang != "auto" && !IsCohereLang(lang)) {
        printf("EP_FALLBACK_LANG %s\n", lang.c_str());
        transcribe_session_free(sess);
        transcribe_model_free(model);
        return 3;
    }
    if (lang == "auto") {
        std::string detected;
        // LANGID role first when the model serves it.
        transcribe_langid_session* lid = nullptr;
        if (transcribe_langid_session_init(model, nullptr, &lid) ==
                TRANSCRIBE_OK && lid) {
            auto audio = ToFloat(pcm, chunks[0].begin, chunks[0].end);
            if (transcribe_langid_run(lid, audio.data(),
                                      (int)audio.size(), nullptr) ==
                TRANSCRIBE_OK) {
                transcribe_langid_candidate cand;
                transcribe_langid_candidate_init(&cand);
                if (transcribe_langid_get_candidate(lid, 0, &cand) ==
                        TRANSCRIBE_OK && cand.code)
                    detected = cand.code;
            }
            transcribe_langid_session_free(lid);
        }
        std::vector<Word> probeWords;
        std::string probeText, probeDetected;
        if (detected.empty() &&
            runChunk(chunks[0], nullptr, probeWords, probeText,
                     probeDetected)) {
            detected = !probeDetected.empty() ? probeDetected
                                              : ScriptLang(probeText);
        }
        if (!detected.empty() && !IsCohereLang(detected)) {
            printf("EP_FALLBACK_LANG %s\n", detected.c_str());
            transcribe_session_free(sess);
            transcribe_model_free(model);
            return 3;
        }
        useLang = detected;  // may stay empty = auto (Latin scripts)
        printf("EP_DETECTED_LANG %s\n",
               useLang.empty() ? "auto" : useLang.c_str());
        fflush(stdout);
    } else {
        printf("EP_DETECTED_LANG %s\n", useLang.c_str());
        fflush(stdout);
    }
    std::vector<Word> all;
    for (size_t i = 0; i < chunks.size(); i++) {
        std::vector<Word> words;
        std::string text, detected;
        bool ok = runChunk(chunks[i],
                           useLang.empty() ? nullptr : useLang.c_str(),
                           words, text, detected);
        if (!ok) {
            transcribe_session_free(sess);
            transcribe_model_free(model);
            return 1;
        }
        if (words.empty() && !text.empty()) {
            // No word timing (should not happen with a specified
            // language): one cue spanning the chunk.
            all.push_back({chunks[i].begin * 1000 / 16000,
                           chunks[i].end * 1000 / 16000, text});
        } else {
            all.insert(all.end(), words.begin(), words.end());
        }
        printf("EP_PROGRESS %zu %zu %lld\n", i + 1, chunks.size(),
               (long long)(chunks[i].end * 1000 / 16000));
        fflush(stdout);
    }
    transcribe_session_free(sess);
    transcribe_model_free(model);
    // Words -> subtitle cues: sentence end, >6s, >42 chars, or a
    // >0.8s gap starts a new cue.
    struct Cue { int64_t t0, t1; std::string text; };
    std::vector<Cue> cues;
    for (auto& w : all) {
        if (w.t1 <= w.t0) w.t1 = w.t0 + 200;
        bool join = false;
        if (!cues.empty()) {
            Cue& last = cues.back();
            size_t maxChars = (useLang == "ja" || useLang == "zh")
                                  ? 28 : 42;
            join = w.t0 - last.t1 <= 800 && w.t1 - last.t0 <= 6000 &&
                   Utf8Len(last.text) + 1 + Utf8Len(w.text) <=
                       maxChars &&
                   !EndsSentence(last.text) &&
                   !(w.t0 - last.t1 > 350 &&
                     Utf8Len(last.text) >= 8);
        }
        if (join) {
            Cue& last = cues.back();
            // Join with a space except ja/zh (no word spacing) and
            // before closing punctuation.
            bool noSpace = useLang == "ja" || useLang == "zh";
            char first = w.text[0];
            if (!noSpace && !last.text.empty() &&
                last.text.back() != ' ' &&
                first != '.' && first != ',' && first != '!' &&
                first != '?' && first != '%')
                last.text += ' ';
            last.text += w.text;
            last.t1 = std::max(last.t1, w.t1);
        } else {
            cues.push_back({w.t0, w.t1, w.text});
        }
    }
    FILE* f = nullptr;
    if (_wfopen_s(&f, srtPath.c_str(), L"wb") != 0 || !f) {
        printf("EP_ERROR cannot write srt\n");
        return 1;
    }
    for (size_t i = 0; i < cues.size(); i++) {
        int64_t t1 = cues[i].t1;
        if (t1 < cues[i].t0 + 800) t1 = cues[i].t0 + 800;
        if (i + 1 < cues.size() && t1 > cues[i + 1].t0)
            t1 = std::max(cues[i].t0 + 200, cues[i + 1].t0);
        if (fprintf(f, "%zu\n%s --> %s\n%s\n\n", i + 1,
                    SrtTime(cues[i].t0).c_str(),
                    SrtTime(t1).c_str(),
                    cues[i].text.c_str()) < 0) {
            fclose(f);
            printf("EP_ERROR cannot write srt\n");
            return 1;
        }
    }
    if (fclose(f) != 0) {
        printf("EP_ERROR cannot write srt\n");
        return 1;
    }
    printf("EP_CUES %zu\n", cues.size());
    return 0;
}
