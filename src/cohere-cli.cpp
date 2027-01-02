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
//   EP_VAD_PROGRESS <done_sec> <total_sec>  (heartbeat)
//   EP_VAD_SEGMENTS <n>
//   EP_DETECTED_LANG <code>
//   EP_PROGRESS <done_chunks> <total_chunks> <end_ms>
//   EP_CUES <n>
// Exit: 0 ok (srt written, may be empty when VAD found no speech),
//       3 language needs whisper fallback (EP_FALLBACK_LANG <code>),
//       4 out of memory (main falls back to whisper, batch Q2),
//       1 error.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <share.h>  // _SH_DENYNO
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include <algorithm>
#include <new>        // std::bad_alloc
#include <exception>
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
// Batch T3: shared language normalization (same alias
// table as main): ISO 639-2 (kor/eng/jpn/zho/rus...),
// country aliases (kr/jp/cn/tw/chs/cht), legacy/variant
// bases (iw/nb/nn/fil) and names resolve to the standard
// base code BEFORE the 14-language check, so --lang kor
// runs Korean and --lang rus falls back as "ru", never
// as an unknown code. Region/script subtags drop after
// the base alias (nb-NO -> no, cmn-Hans-CN -> zh).
// "auto" stays auto; und/zxx/mul/mis -> "und".
static std::string NormalizeLangCode(const std::string& c) {
    std::string v;
    for (char ch : c) {
        if (ch == ' ' || ch == '\t') continue;
        v += ch == '_' ? '-'
                       : (char)tolower((unsigned char)ch);
    }
    if (v == "auto") return "auto";
    if (v == "und" || v == "zxx" || v == "mul" || v == "mis")
        return "und";
    static const std::pair<const char*, const char*> kNames[] = {
        {"korean", "ko"}, {"english", "en"}, {"japanese", "ja"},
        {"chinese", "zh"}, {"spanish", "es"}, {"french", "fr"},
        {"german", "de"}, {"italian", "it"}, {"portuguese", "pt"},
        {"russian", "ru"}, {"vietnamese", "vi"}, {"thai", "th"},
        {"arabic", "ar"}, {"hindi", "hi"}, {"dutch", "nl"},
        {"polish", "pl"}, {"turkish", "tr"}, {"ukrainian", "uk"},
    };
    for (auto& n : kNames)
        if (v == n.first) return n.second;
    std::string base = v.substr(0, v.find('-'));
    static const std::pair<const char*, const char*> kAlias[] = {
        {"kr", "ko"}, {"jp", "ja"}, {"cn", "zh"}, {"tw", "zh"},
        {"hk", "zh"}, {"chs", "zh"}, {"cht", "zh"},
        {"iw", "he"}, {"in", "id"}, {"ji", "yi"}, {"jv", "jw"},
        {"nb", "no"}, {"nn", "no"}, {"fil", "tl"},
        {"kor", "ko"}, {"eng", "en"}, {"jpn", "ja"},
        {"zho", "zh"}, {"chi", "zh"}, {"cmn", "zh"},
        {"spa", "es"}, {"fra", "fr"}, {"fre", "fr"},
        {"deu", "de"}, {"ger", "de"}, {"ita", "it"},
        {"por", "pt"}, {"rus", "ru"}, {"vie", "vi"},
        {"tha", "th"}, {"ind", "id"}, {"ara", "ar"},
        {"hin", "hi"}, {"nld", "nl"}, {"dut", "nl"},
        {"pol", "pl"}, {"tur", "tr"}, {"ukr", "uk"},
        {"ces", "cs"}, {"cze", "cs"}, {"dan", "da"},
        {"fin", "fi"}, {"nor", "no"}, {"nob", "no"},
        {"nno", "no"}, {"swe", "sv"}, {"ell", "el"},
        {"gre", "el"}, {"heb", "he"}, {"fas", "fa"},
        {"per", "fa"}, {"urd", "ur"}, {"ben", "bn"},
        {"tam", "ta"}, {"tel", "te"}, {"mal", "ml"},
        {"kan", "kn"}, {"mar", "mr"}, {"pan", "pa"},
        {"guj", "gu"}, {"ori", "or"}, {"asm", "as"},
        {"sin", "si"}, {"nep", "ne"}, {"khm", "km"},
        {"lao", "lo"}, {"mya", "my"}, {"bur", "my"},
        {"kat", "ka"}, {"geo", "ka"}, {"hye", "hy"},
        {"arm", "hy"}, {"aze", "az"}, {"kaz", "kk"},
        {"kir", "ky"}, {"tgk", "tg"}, {"tuk", "tk"},
        {"uzb", "uz"}, {"mon", "mn"}, {"pus", "ps"},
        {"snd", "sd"}, {"amh", "am"}, {"hau", "ha"},
        {"ibo", "ig"}, {"yor", "yo"}, {"som", "so"},
        {"swa", "sw"}, {"afr", "af"}, {"eus", "eu"},
        {"baq", "eu"}, {"cat", "ca"}, {"glg", "gl"},
        {"isl", "is"}, {"ice", "is"}, {"gle", "ga"},
        {"cym", "cy"}, {"wel", "cy"}, {"lat", "la"},
        {"lit", "lt"}, {"lav", "lv"}, {"est", "et"},
        {"slk", "sk"}, {"slo", "sk"}, {"slv", "sl"},
        {"hrv", "hr"}, {"srp", "sr"}, {"bos", "bs"},
        {"mkd", "mk"}, {"mac", "mk"}, {"bul", "bg"},
        {"ron", "ro"}, {"rum", "ro"}, {"hun", "hu"},
        {"bel", "be"}, {"msa", "ms"}, {"may", "ms"},
        {"tgl", "tl"}, {"jav", "jw"}, {"sun", "su"},
        {"bak", "ba"}, {"bod", "bo"}, {"tib", "bo"},
        {"bre", "br"}, {"fao", "fo"}, {"ltz", "lb"},
        {"lin", "ln"}, {"mlg", "mg"}, {"mri", "mi"},
        {"mao", "mi"}, {"mlt", "mt"}, {"oci", "oc"},
        {"san", "sa"}, {"tat", "tt"}, {"yid", "yi"},
    };
    for (auto& a : kAlias)
        if (base == a.first) return a.second;
    return base;
}
// Batch J D10: --lang must be a plain code (auto or 2-3
// lowercase letters after normalization); anything else is
// an error, never passed through to the model run.
static bool ValidLangFormat(const std::string& c) {
    if (c == "auto") return true;
    if (c.size() < 2 || c.size() > 3) return false;
    for (char ch : c)
        if (ch < 'a' || ch > 'z') return false;
    return true;
}
// LANGID aliases -> canonical codes. Batch T3: the
// shared normalization above already resolved iw/nb/fil
// and ISO 639-2; this stays as the LANGID entry point.
static std::string CanonicalLangAlias(const std::string& c) {
    return NormalizeLangCode(c);
}
// Batch W2 item 15: a LANGID decision is confirmed only
// by confidence >= 0.5 or by the probe/script agreeing.
// A low-confidence guess with no confirmation must not be
// forced even when it names a supported language; main
// falls back to whisper auto-detect instead. Pure.
static bool LangIdConfirmed(double conf, bool probeAgrees,
                            bool scriptAgrees) {
    return conf >= 0.5 || probeAgrees || scriptAgrees;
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
// Batch P3: RF64 ds64 chunk -- the 64-bit RIFF/data sizes
// for files past 4GB (the 32-bit fields carry 0xFFFFFFFF).
// Payload: riffSize64, dataSize64, sampleCount64,
// tableLength32, then optional chunk-size table entries.
// Pure; selftested.
static bool ParseDs64Chunk(const unsigned char* d, size_t n,
                           uint64_t& riffSize64,
                           uint64_t& dataSize64,
                           uint64_t& sampleCount64) {
    if (!d || n < 28) return false;
    memcpy(&riffSize64, d, 8);
    memcpy(&dataSize64, d + 8, 8);
    memcpy(&sampleCount64, d + 16, 8);
    uint32_t tableLen = 0;
    memcpy(&tableLen, d + 24, 4);
    // Each table entry is 12 bytes; a table that does not
    // fit the chunk means the header is corrupt.
    if (28 + (uint64_t)tableLen * 12 > n) return false;
    return true;
}
// Stream the WAV data chunk straight into pcm. The old version
// held the whole file in a byte buffer AND the int16 copy at
// once (~4 bytes/sample peak); a multi-hour file is now just
// the pcm itself. err separates cannot-open / no-data /
// out-of-memory for the EP_ERROR line.
static bool ReadWav16kMono(const std::wstring& path,
                           std::vector<int16_t>& pcm,
                           std::string& err) {
    FILE* f = nullptr;
    // v2.0.77: the parent holds the reserved temp WAV with a
    // GENERIC_WRITE handle (name pinning, share READ|WRITE).
    // _wfopen_s defaults to deny-write sharing, so the open
    // failed with a sharing violation on every extraction
    // ("cannot open wav"). _SH_DENYNO allows the held handle.
    errno_t openErr = 0;
    f = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
    if (!f) {
        openErr = errno;
        err = "cannot open wav (errno " +
              std::to_string((int)openErr) + ": " +
              (openErr == EACCES
                   ? "access denied / file locked by another handle"
                   : openErr == ENOENT ? "file not found"
                                       : "open failed") +
              ")";
        return false;
    }
    auto fail = [&](const char* why) {
        fclose(f);
        pcm.clear();
        err = why;
        return false;
    };
    if (_fseeki64(f, 0, SEEK_END) != 0) return fail("cannot seek wav");
    long long size = _ftelli64(f);  // ftell is 32-bit on Windows
    if (size < 12 || _fseeki64(f, 0, SEEK_SET) != 0)
        return fail("wav too small");
    unsigned char riff[12];
    if (fread(riff, 1, 12, f) != 12) return fail("cannot read wav");
    // RIFF/WAVE magic + declared size: a truncated file (ffmpeg
    // killed mid-extract) must fail here, not transcribe the
    // surviving prefix as if it were the whole audio.
    bool rf64 = memcmp(riff, "RF64", 4) == 0;
    if ((!rf64 && memcmp(riff, "RIFF", 4) != 0) ||
        memcmp(riff + 8, "WAVE", 4) != 0)
        return fail("not a RIFF/WAVE file");
    uint32_t riffSize;
    memcpy(&riffSize, riff + 4, 4);
    if (riffSize < 4) return fail("bad RIFF size in wav");
    if (riffSize != 0xFFFFFFFFu && 8LL + riffSize > size)
        return fail("truncated wav (RIFF size beyond file)");
    bool haveFmt = false;
    bool haveDs64 = false;
    uint64_t ds64DataSize = 0;
    long long off = 12;
    while (off + 8 <= size) {
        unsigned char hdr[8];
        if (_fseeki64(f, off, SEEK_SET) != 0 ||
            fread(hdr, 1, 8, f) != 8)
            return fail("cannot read wav chunk header");
        uint32_t sz;
        memcpy(&sz, hdr + 4, 4);
        // Batch P3: RF64 placeholder sizes resolve through
        // ds64 (data chunk); any other 0xFFFFFFFF chunk
        // size is unsupported here, not a 4GB chunk.
        uint64_t chunkSize = sz;
        if (sz == 0xFFFFFFFFu) {
            if (memcmp(hdr, "data", 4) == 0 && haveDs64)
                chunkSize = ds64DataSize;
            else
                return fail("unsupported RF64 chunk size in wav");
        }
        long long avail = size - (off + 8);
        if (chunkSize > (uint64_t)avail)
            return fail("truncated wav chunk");
        if (memcmp(hdr, "ds64", 4) == 0) {
            if (chunkSize < 28 || chunkSize > 1024 * 1024)
                return fail("bad ds64 chunk in wav");
            std::vector<unsigned char> payload(
                (size_t)chunkSize);
            if (fread(payload.data(), 1, payload.size(), f) !=
                payload.size())
                return fail("cannot read wav ds64");
            uint64_t riff64 = 0, samples64 = 0;
            if (!ParseDs64Chunk(payload.data(), payload.size(),
                                riff64, ds64DataSize,
                                samples64))
                return fail("bad ds64 chunk in wav");
            if (riff64 != 0xFFFFFFFFFFFFFFFFull &&
                riff64 > (uint64_t)size)
                return fail("truncated wav (RF64 size beyond file)");
            haveDs64 = true;
        } else if (memcmp(hdr, "fmt ", 4) == 0) {
            if (chunkSize < 16) return fail("bad fmt chunk in wav");
            unsigned char fmt[40] = {};
            size_t want = chunkSize < sizeof fmt
                              ? (size_t)chunkSize
                              : sizeof fmt;
            if (fread(fmt, 1, want, f) != want)
                return fail("cannot read wav fmt");
            uint16_t format, channels, blockAlign, bits;
            uint32_t rate, byteRate;
            memcpy(&format, fmt, 2);
            memcpy(&channels, fmt + 2, 2);
            memcpy(&rate, fmt + 4, 4);
            memcpy(&byteRate, fmt + 8, 4);
            memcpy(&blockAlign, fmt + 12, 2);
            memcpy(&bits, fmt + 14, 2);
            bool pcmFormat = format == 1;
            if (format == 0xFFFE && chunkSize >= 40) {
                // WAVE_FORMAT_EXTENSIBLE: SubFormat GUID starts
                // with the real format tag (1 = PCM).
                uint16_t sub;
                memcpy(&sub, fmt + 24, 2);
                pcmFormat = sub == 1;
            }
            if (!pcmFormat || channels != 1 || rate != 16000 ||
                bits != 16 || blockAlign != 2 || byteRate != 32000)
                return fail("wav is not 16kHz mono 16-bit PCM");
            haveFmt = true;
        } else if (memcmp(hdr, "data", 4) == 0) {
            if (!haveFmt) return fail("wav data before fmt");
            if (chunkSize < 2 || (chunkSize & 1) != 0)
                return fail("bad data chunk size in wav");
            try {
                pcm.resize((size_t)(chunkSize / 2));
            } catch (const std::bad_alloc&) {
                return fail("wav too large (out of memory)");
            }
            size_t want = pcm.size() * 2;
            size_t got = fread(pcm.data(), 1, want, f);
            bool readErr = ferror(f) != 0;
            if (fclose(f) != 0 && got == want) {
                pcm.clear();
                err = "cannot close wav";
                return false;
            }
            if (got != want || readErr) {
                pcm.clear();
                pcm.shrink_to_fit();
                err = "truncated wav data";
                return false;
            }
            return true;
        }
        off += 8 + (long long)chunkSize + (long long)(chunkSize & 1);
        if (off > size) return fail("truncated wav chunk padding");
    }
    return fail(haveFmt ? "no data chunk in wav"
                        : "no fmt chunk in wav");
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
// Batch R3: convert straight into the destination buffer
// (capped), no intermediate vector + insert copy.
static void AppendFloat(const std::vector<int16_t>& pcm,
                        int64_t begin, int64_t end,
                        std::vector<float>& out, size_t cap) {
    begin = std::max<int64_t>(0, begin);
    end = std::min<int64_t>((int64_t)pcm.size(), end);
    if (end <= begin || out.size() >= cap) return;
    size_t want = std::min((size_t)(end - begin),
                           cap - out.size());
    size_t at = out.size();
    out.resize(at + want);
    for (size_t i = 0; i < want; i++)
        out[at + i] = pcm[(size_t)begin + i] / 32768.0f;
}
struct Span { int64_t begin, end; };  // samples
// Silero VAD (whisper.cpp ggml bin loads in transcribe.cpp) in
// 60-second windows (batch Q2: the old 10-minute window held a
// 38MB float copy and printed nothing for its whole run, so a
// slow CPU tripped main's no-output wedge limit; 60s windows
// heartbeat via EP_VAD_PROGRESS and hold ~4MB); segments
// merged across <0.7s gaps, chunks capped at 30s, padded
// 0.2s. Empty result = no speech (no hallucination).
// Batch M M4: one VAD segment must lie inside its window.
// Pure; unit-checked by --selftest.
static bool VadSegmentValid(int64_t start, int64_t end,
                            int64_t windowSize) {
    return start >= 0 && end > start && end <= windowSize;
}
// Batch W2 item 1: each 60s core window is fed to Silero
// with 2s of context on both sides, and only the part of a
// segment inside the core is adopted (clipped at the core
// edge; the neighbouring window adopts the rest and the
// merge below rejoins them). Without the overlap an
// utterance straddling a window boundary was split into
// two sub-min_speech fragments and dropped entirely.
// Pure; selftested.
static bool VadClipToCore(int64_t segBegin, int64_t segEnd,
                          int64_t coreBegin, int64_t coreEnd,
                          int64_t& outBegin, int64_t& outEnd) {
    outBegin = std::max(segBegin, coreBegin);
    outEnd = std::min(segEnd, coreEnd);
    return outEnd > outBegin;
}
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
            TRANSCRIBE_OK || !model) {
        // Header contract: *out_model is NULL on failure;
        // free anyway (NULL-safe) in case a build differs.
        if (model) transcribe_model_free(model);
        return false;
    }
    transcribe_vad_session* sess = nullptr;
    bool ok = transcribe_vad_session_init(model, nullptr, &sess) ==
                  TRANSCRIBE_OK && sess;
    std::vector<Span> segs;
    if (ok) {
        const int64_t kWin = 16000LL * 60;  // batch Q2
        const int64_t kOverlap = 16000LL * 2;  // W2 item 1
        for (int64_t base = 0; base < (int64_t)pcm.size() && ok;
             base += kWin) {
            printf("EP_VAD_PROGRESS %lld %lld\n",
                   (long long)(base / 16000),
                   (long long)(pcm.size() / 16000));
            fflush(stdout);
            int64_t extBegin = std::max<int64_t>(0, base - kOverlap);
            int64_t extEnd = std::min<int64_t>(
                (int64_t)pcm.size(), base + kWin + kOverlap);
            auto win = ToFloat(pcm, extBegin, extEnd);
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
            // Batch M M4: result/segment lookup failures
            // fail the whole VAD (caller falls back to
            // fixed chunks); silently skipping a segment
            // dropped speech without a trace.
            if (transcribe_vad_get_result(sess, &res) !=
                    TRANSCRIBE_OK ||
                res.n_segments < 0 ||
                res.n_segments > (int)win.size() / 1600 + 1) {
                ok = false;
                break;
            }
            for (int i = 0; i < res.n_segments && ok; i++) {
                transcribe_vad_segment s;
                transcribe_vad_segment_init(&s);
                if (transcribe_vad_get_segment(sess, i, &s) !=
                        TRANSCRIBE_OK ||
                    !VadSegmentValid(s.start_sample, s.end_sample,
                                     (int64_t)win.size())) {
                    ok = false;
                    break;
                }
                int64_t clipBegin = 0, clipEnd = 0;
                if (VadClipToCore(extBegin + s.start_sample,
                                  extBegin + s.end_sample, base,
                                  std::min<int64_t>(
                                      (int64_t)pcm.size(),
                                      base + kWin),
                                  clipBegin, clipEnd))
                    segs.push_back({clipBegin, clipEnd});
            }
        }
    }
    if (sess) transcribe_vad_session_free(sess);
    transcribe_model_free(model);
    if (!ok) return false;
    // Batch F C11: clamp to the audio, drop empty/inverted,
    // sort, and merge overlaps before chunking.
    {
        std::vector<Span> clean;
        for (auto& sg : segs) {
            sg.begin = std::max<int64_t>(
                0, std::min<int64_t>(sg.begin,
                                     (int64_t)pcm.size()));
            sg.end = std::max<int64_t>(
                0, std::min<int64_t>(sg.end,
                                     (int64_t)pcm.size()));
            if (sg.end > sg.begin) clean.push_back(sg);
        }
        std::sort(clean.begin(), clean.end(),
                  [](const Span& a, const Span& b) {
                      return a.begin < b.begin;
                  });
        segs.clear();
        for (auto& sg : clean) {
            if (!segs.empty() && sg.begin <= segs.back().end)
                segs.back().end =
                    std::max(segs.back().end, sg.end);
            else
                segs.push_back(sg);
        }
    }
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
    // Padding must not overlap neighbours (the overlap region
    // would be transcribed twice and duplicate words).
    for (size_t i = 1; i < chunks.size(); i++) {
        if (chunks[i].begin < chunks[i - 1].end) {
            int64_t mid =
                (chunks[i].begin + chunks[i - 1].end) / 2;
            chunks[i - 1].end = mid;
            chunks[i].begin = mid;
        }
    }
    chunks.erase(
        std::remove_if(chunks.begin(), chunks.end(),
                       [](const Span& c) { return c.end <= c.begin; }),
        chunks.end());
    // Batch L B17: force-split any chunk over 30s. A single
    // long VAD segment (max_speech_ms is advisory in some
    // builds) plus padding used to reach the model whole and
    // get truncated/rejected. Split at the quietest 100ms
    // window in the last 2s before the cap so words are not
    // cut mid-syllable when a pause exists.
    {
        std::vector<Span> split;
        for (auto& c : chunks) {
            int64_t begin = c.begin;
            while (c.end - begin > kMax) {
                int64_t limit = begin + kMax;
                int64_t searchFrom =
                    std::max(begin + kMax / 2, limit - 16000 * 2);
                int64_t bestAt = limit;
                double bestEnergy = -1;
                const int64_t kWin = 1600;  // 100ms
                for (int64_t at = searchFrom; at + kWin <= limit;
                     at += 800) {
                    double energy = 0;
                    for (int64_t i = at; i < at + kWin; i++) {
                        double v = pcm[(size_t)i] / 32768.0;
                        energy += v * v;
                    }
                    if (bestEnergy < 0 || energy < bestEnergy) {
                        bestEnergy = energy;
                        bestAt = at + kWin / 2;
                    }
                }
                split.push_back({begin, bestAt});
                begin = bestAt;
            }
            split.push_back({begin, c.end});
        }
        chunks = split;
    }
    return true;
}
// Script-based language guess from a transcript (auto mode when the
// model has no LANGID role): unambiguous scripts only.
static std::string ScriptLang(const std::string& utf8) {
    int hangul = 0, kana = 0, han = 0, arabic = 0, greek = 0,
        latin = 0, cyrillic = 0, hebrew = 0, thai = 0,
        devanagari = 0, bengali = 0, tamil = 0, telugu = 0,
        kannada = 0, malayalam = 0, gujarati = 0, punjabi = 0,
        georgian = 0, armenian = 0, ethiopic = 0, myanmar = 0,
        khmer = 0, lao = 0, sinhala = 0;
    // Cyrillic language-specific letters (batch K A14).
    int ukr = 0, ukrWeak = 0, rus = 0, srp = 0, mkd = 0,
        bel = 0;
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
        else if (cp >= 0x0400 && cp <= 0x04FF) {
            cyrillic++;
            // Batch T3: і (U+0456) is Belarusian too, so
            // it is only weak Ukrainian evidence; ї/є/ґ
            // are Ukrainian-specific, ў is Belarusian.
            if (cp == 0x0456 || cp == 0x0406)
                ukrWeak++;  // і
            else if (cp == 0x0457 || cp == 0x0454 ||
                     cp == 0x0491 || cp == 0x0407 ||
                     cp == 0x0404 || cp == 0x0490)
                ukr++;  // ї є ґ
            else if (cp == 0x045E || cp == 0x040E)
                bel++;  // ў
            else if (cp == 0x044B || cp == 0x044D || cp == 0x0451 ||
                     cp == 0x042B || cp == 0x042D || cp == 0x0401)
                rus++;  // ы э ё
            else if (cp == 0x0452 || cp == 0x045B || cp == 0x045F ||
                     cp == 0x0402 || cp == 0x040B || cp == 0x040F)
                srp++;  // ђ ћ џ
            else if (cp == 0x0453 || cp == 0x045C || cp == 0x0403 ||
                     cp == 0x040C)
                mkd++;  // ѓ ќ
        }
        else if (cp >= 0x0590 && cp <= 0x05FF) hebrew++;
        else if (cp >= 0x0E00 && cp <= 0x0E7F) thai++;
        else if (cp >= 0x0900 && cp <= 0x097F) devanagari++;
        else if (cp >= 0x0980 && cp <= 0x09FF) bengali++;
        else if (cp >= 0x0B80 && cp <= 0x0BFF) tamil++;
        else if (cp >= 0x0C00 && cp <= 0x0C7F) telugu++;
        else if (cp >= 0x0C80 && cp <= 0x0CFF) kannada++;
        else if (cp >= 0x0D00 && cp <= 0x0D7F) malayalam++;
        else if (cp >= 0x0A80 && cp <= 0x0AFF) gujarati++;
        else if (cp >= 0x0A00 && cp <= 0x0A7F) punjabi++;
        else if (cp >= 0x10A0 && cp <= 0x10FF) georgian++;
        else if (cp >= 0x0530 && cp <= 0x058F) armenian++;
        else if (cp >= 0x1200 && cp <= 0x137F) ethiopic++;
        else if (cp >= 0x1000 && cp <= 0x109F) myanmar++;
        else if (cp >= 0x1780 && cp <= 0x17FF) khmer++;
        else if (cp >= 0x0E80 && cp <= 0x0EFF) lao++;
        else if (cp >= 0x0D80 && cp <= 0x0DFF) sinhala++;
        else if ((cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') ||
                 (cp >= 0x00C0 && cp <= 0x024F) ||
                 (cp >= 0x1E00 && cp <= 0x1EFF)) latin++;
    }
    // Batch M M4: one stray character must not decide the
    // language (an English probe quoting a single Hangul /
    // kana / Cyrillic letter used to flip the whole file).
    // A script decides only with >= 2 letters forming a
    // majority of all counted letters; otherwise "" lets
    // LANGID / the und whisper fallback decide.
    int total = hangul + kana + han + arabic + greek + latin +
                cyrillic + hebrew + thai + devanagari + bengali +
                tamil + telugu + kannada + malayalam + gujarati +
                punjabi + georgian + armenian + ethiopic +
                myanmar + khmer + lao + sinhala;
    auto dominant = [&](int n) { return n >= 2 && n * 2 > total; };
    if (dominant(hangul)) return "ko";
    // Batch O2: kana must be >= 20% of kana+han; han-dominant
    // Chinese quoting two kana is Chinese, not Japanese.
    if (kana >= 2 && kana * 4 >= han &&
        (kana + han) * 2 > total)
        return "ja";
    if (dominant(han)) return "zh";
    // Batch T3 item 5: Arabic script is ar/fa/ur/ps and
    // Devanagari is hi/mr/ne -- the script alone must not
    // assert ar/hi. "und" lets LANGID decide, or whisper
    // auto-detect on fallback.
    if (dominant(arabic)) return "und";
    if (dominant(devanagari)) return "und";
    if (dominant(greek)) return "el";
    // Batch K A14: scripts outside Cohere's 14 must name a
    // fallback language (or "und" when the script alone
    // cannot decide, e.g. generic Cyrillic) instead of
    // returning "" and running the whole file in auto mode,
    // which produced garbage for Russian/Thai/Hebrew etc.
    struct ScriptHit { int n; const char* code; };
    ScriptHit hits[] = {
        {hebrew, "he"}, {thai, "th"},
        {bengali, "bn"}, {tamil, "ta"}, {telugu, "te"},
        {kannada, "kn"}, {malayalam, "ml"}, {gujarati, "gu"},
        {punjabi, "pa"}, {georgian, "ka"}, {armenian, "hy"},
        {ethiopic, "am"}, {myanmar, "my"}, {khmer, "km"},
        {lao, "lo"}, {sinhala, "si"},
    };
    const ScriptHit* best = nullptr;
    for (auto& h : hits)
        if (h.n > 0 && (!best || h.n > best->n)) best = &h;
    if (dominant(cyrillic) && (!best || cyrillic >= best->n)) {
        // Language-specific letters need >= 2 hits too;
        // Ukrainian needs a specific letter (ї/є/ґ), і
        // alone is Belarusian-compatible (batch T3).
        if (bel >= 2 && bel >= ukr && bel >= srp && bel >= mkd)
            return "be";
        if (ukr >= 1 && ukr + ukrWeak >= 2 &&
            ukr + ukrWeak >= rus && ukr >= srp && ukr >= mkd)
            return "uk";
        if (rus >= 2 && rus >= srp && rus >= mkd) return "ru";
        if (srp >= 2 && srp >= mkd) return "sr";
        if (mkd >= 2) return "mk";
        return "und";  // Cyrillic, language indeterminate
    }
    if (best && dominant(best->n)) return best->code;
    return "";
}
// Batch K A14: LANGID sample from short chunks. Picks used
// to skip every chunk under 1s, so a file of short
// utterances gave LANGID nothing and the language fell to a
// single short probe. A sample now concatenates the picked
// chunk with its neighbours (speech only, gaps dropped).
// Batch R3: hard-capped at exactly 3s (48000 samples) --
// a single long first chunk used to feed up to 30s to
// LANGID -- and converted without intermediate copies.
static const size_t kLangEvidenceSamples = 16000 * 3;
static std::vector<float> LangIdSample(
    const std::vector<int16_t>& pcm,
    const std::vector<Span>& chunks, size_t pick) {
    std::vector<float> out;
    out.reserve(kLangEvidenceSamples);
    auto append = [&](const Span& c) {
        AppendFloat(pcm, c.begin, c.end, out,
                    kLangEvidenceSamples);
    };
    append(chunks[pick]);
    size_t lo = pick, hi = pick;
    while (out.size() < kLangEvidenceSamples &&
           (lo > 0 || hi + 1 < chunks.size())) {
        if (hi + 1 < chunks.size()) append(chunks[++hi]);
        if (out.size() >= kLangEvidenceSamples) break;
        if (lo > 0) append(chunks[--lo]);
    }
    return out;
}
// Batch R3 + T3 item 6 probe audio: speech chunks only,
// gaps dropped, hard-capped at 3s -- but sampled from
// the beginning, middle and end of the speech instead
// of only the first 3s, so an opening in another
// language (credits, intro) cannot flip the LANGID
// decision for the whole file. Speech at or under 3s is
// fed whole. Pure; selftested.
static std::vector<float> ProbeAudio(
    const std::vector<int16_t>& pcm,
    const std::vector<Span>& chunks) {
    std::vector<float> out;
    out.reserve(kLangEvidenceSamples);
    int64_t totalSpeech = 0;
    for (auto& c : chunks)
        if (c.end > c.begin) totalSpeech += c.end - c.begin;
    if (totalSpeech <= (int64_t)kLangEvidenceSamples) {
        for (auto& c : chunks)
            AppendFloat(pcm, c.begin, c.end, out,
                        kLangEvidenceSamples);
        return out;
    }
    // Three 1s windows at speech offsets 0, middle, end.
    const int64_t win = (int64_t)kLangEvidenceSamples / 3;
    int64_t starts[3] = {0, (totalSpeech - win) / 2,
                         totalSpeech - win};
    for (int w = 0; w < 3; w++) {
        int64_t wantBegin = starts[w];
        int64_t wantEnd = wantBegin + win;
        int64_t speechPos = 0;
        for (auto& c : chunks) {
            if (c.end <= c.begin) continue;
            int64_t len = c.end - c.begin;
            int64_t lo = std::max(wantBegin, speechPos);
            int64_t hi = std::min(wantEnd, speechPos + len);
            if (hi > lo)
                AppendFloat(pcm, c.begin + (lo - speechPos),
                            c.begin + (hi - speechPos), out,
                            kLangEvidenceSamples);
            speechPos += len;
            if (speechPos >= wantEnd) break;
        }
    }
    return out;
}
struct Word {
    int64_t t0, t1;
    std::string text;
    int chunk = -1;  // batch W2 item 12: origin chunk
};
// Batch W2 item 12: a repeated word is a chunk-boundary
// duplicate only when it comes from a DIFFERENT chunk,
// starts within 300ms of the previous same word, and the
// two actually overlap in time. A fast real repeat inside
// one chunk ("ne ne" 200ms apart) is speech, not a dup.
// Pure; selftested.
static bool IsChunkBoundaryDup(const std::string& prevText,
                               int64_t prevT0, int64_t prevT1,
                               int prevChunk,
                               const std::string& text, int64_t t0,
                               int chunk) {
    return prevChunk >= 0 && chunk >= 0 && prevChunk != chunk &&
           prevText == text && std::llabs(prevT0 - t0) <= 300 &&
           prevT1 > t0;
}
// Batch O2: clamp a word to its chunk. The start used to
// clamp only to the whole audio, so a future start beyond
// the chunk end survived (and dragged the end with it).
// End keeps its +1s grace. Pure; selftested.
static std::pair<int64_t, int64_t> ClampChunkWordTimes(
    int64_t offMs, int64_t chunkEndMs, int64_t totalMs,
    int64_t w0Ms, int64_t w1Ms) {
    int64_t startCap = std::min(chunkEndMs, totalMs);
    int64_t t0 = w0Ms < 0 ? offMs
                 : w0Ms > startCap - offMs
                     ? startCap
                     : offMs + w0Ms;
    if (t0 < offMs) t0 = offMs;
    int64_t endCap = std::min(chunkEndMs + 1000, totalMs);
    int64_t t1 = w1Ms < 0 ? offMs
                 : w1Ms > endCap - offMs ? endCap
                                         : offMs + w1Ms;
    if (t1 < t0) t1 = t0;
    return {t0, t1};
}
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
// Batch F C11: SRT text must not contain raw newlines.
static std::string SanitizeSrtText(std::string t) {
    for (auto& c : t)
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
    size_t a = t.find_first_not_of(' ');
    size_t b = t.find_last_not_of(' ');
    if (a == std::string::npos) return "";
    std::string out;
    bool lastSpace = false;
    for (size_t i = a; i <= b; i++) {
        if (t[i] == ' ') {
            if (lastSpace) continue;
            lastSpace = true;
        } else {
            lastSpace = false;
        }
        out += t[i];
    }
    return out;
}
// Batch M M4: pure selftest (ScriptLang thresholds, VAD
// segment validity). No backend/model needed.
static int RunCohereSelfTest() {
    bool ok = true;
    auto check = [&](bool cond) { ok = ok && cond; };
    // English probe + one stray Hangul/kana letter: no flip.
    check(ScriptLang("hello world this is english "
                     "\xEC\x95\x88") == "");
    check(ScriptLang("hello world this is english "
                     "\xE3\x81\x82") == "");
    // Dominant scripts still decide.
    check(ScriptLang("\xEC\x95\x88\xEB\x85\x95\xED\x95\x98"
                     "\xEC\x84\xB8\xEC\x9A\x94") == "ko");
    check(ScriptLang("\xE3\x81\x93\xE3\x82\x93\xE3\x81\xAB"
                     "\xE3\x81\xA1\xE3\x81\xAF\xE4\xB8\x96"
                     "\xE7\x95\x8C") == "ja");
    check(ScriptLang("\xE0\xB8\xAA\xE0\xB8\xA7\xE0\xB8\xB1"
                     "\xE0\xB8\xAA\xE0\xB8\x94\xE0\xB8\xB5") ==
          "th");
    // Generic Cyrillic -> und; >=2 Ukrainian letters -> uk.
    check(ScriptLang("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2"
                     "\xD0\xB5\xD1\x82 \xD0\xBC\xD0\xB8"
                     "\xD1\x80") == "und");
    check(ScriptLang("\xD0\xBF\xD1\x80\xD0\xB8\xD0\xB2"
                     "\xD1\x96\xD1\x82 \xD1\x97\xD1\x96") ==
          "uk");
    // Latin majority + minority Arabic: undecided.
    check(ScriptLang("hello world \xD8\xB3\xD9\x84\xD8\xA7"
                     "\xD9\x85") == "");
    // Batch O2: han-dominant Chinese + two kana is zh, and
    // word starts clamp to the chunk end, not the future.
    {
        std::string zh;
        for (int i = 0; i < 30; i++) zh += "\xE4\xB8\xAD";
        zh += "\xE3\x81\x82\xE3\x81\x84";
        check(ScriptLang(zh) == "zh");
        auto future = ClampChunkWordTimes(10000, 20000, 60000,
                                          999999, 1000000);
        check(future.first == 20000 && future.second == 21000);
        auto normal = ClampChunkWordTimes(10000, 20000, 60000,
                                          500, 900);
        check(normal.first == 10500 && normal.second == 10900);
        auto neg = ClampChunkWordTimes(10000, 20000, 60000,
                                       -5000, -4000);
        check(neg.first == 10000 && neg.second == 10000);
    }
    // Batch P3: RF64 ds64 parsing (real 64-bit data size).
    {
        unsigned char ds[28] = {};
        uint64_t riff64 = 5000000000ull, data64 = 4999999000ull,
                 samples = 2499999500ull;
        memcpy(ds, &riff64, 8);
        memcpy(ds + 8, &data64, 8);
        memcpy(ds + 16, &samples, 8);
        uint64_t r = 0, d = 0, n = 0;
        check(ParseDs64Chunk(ds, sizeof ds, r, d, n) &&
              r == riff64 && d == data64 && n == samples);
        check(!ParseDs64Chunk(ds, 20, r, d, n));
        uint32_t badTable = 3;  // table overruns the chunk
        memcpy(ds + 24, &badTable, 4);
        check(!ParseDs64Chunk(ds, sizeof ds, r, d, n));
    }
    // Batch R3: LANGID sample hard cap + speech-only probe.
    {
        std::vector<int16_t> pcm(16000 * 40, 1000);
        std::vector<Span> one{{0, 16000 * 30}};
        check(LangIdSample(pcm, one, 0).size() == 48000);
        check(ProbeAudio(pcm, one).size() == 48000);
        // Gap between chunks is dropped, not fed as silence.
        std::vector<int16_t> pcm2(16000 * 10, 0);
        for (int i = 0; i < 16000; i++) pcm2[i] = 16384;
        for (int i = 16000 * 5; i < 16000 * 6; i++)
            pcm2[i] = -16384;
        std::vector<Span> two{{0, 16000},
                              {16000 * 5, 16000 * 6}};
        auto probe = ProbeAudio(pcm2, two);
        check(probe.size() == 32000);
        check(probe.size() == 32000 && probe[0] > 0.4f &&
              probe[16000] < -0.4f);
        auto sample = LangIdSample(pcm2, two, 0);
        check(sample.size() == 32000);
    }
    check(IsCohereLang("ko") && !IsCohereLang("ru") &&
          !IsCohereLang("auto"));
    check(VadSegmentValid(0, 16000, 16000));
    check(!VadSegmentValid(-1, 10, 16000));
    check(!VadSegmentValid(10, 10, 16000));
    check(!VadSegmentValid(0, 16001, 16000));
    // Batch T3 items 3/5/6.
    check(NormalizeLangCode("kor") == "ko");
    check(NormalizeLangCode("kr") == "ko");
    check(NormalizeLangCode("jp") == "ja");
    check(NormalizeLangCode("cn") == "zh");
    check(NormalizeLangCode("tw") == "zh");
    check(NormalizeLangCode("chs") == "zh");
    check(NormalizeLangCode("cht") == "zh");
    check(NormalizeLangCode("rus") == "ru");
    check(NormalizeLangCode("nb-NO") == "no");
    check(NormalizeLangCode("fil-PH") == "tl");
    check(NormalizeLangCode("iw-IL") == "he");
    check(NormalizeLangCode("cmn-Hans-CN") == "zh");
    check(IsCohereLang(NormalizeLangCode("kor")));
    check(IsCohereLang(NormalizeLangCode("ell")));
    check(IsCohereLang(NormalizeLangCode("ara")));
    // Arabic / Devanagari script alone is und, not ar/hi.
    check(ScriptLang("\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85 "
                     "\xD8\xB3\xD9\x84\xD8\xA7\xD9\x85") ==
          "und");
    check(ScriptLang("\xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8"
                     "\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87 "
                     "\xE0\xA4\xA8\xE0\xA4\xAE\xE0\xA4\xB8"
                     "\xE0\xA5\x8D\xE0\xA4\xA4\xE0\xA5\x87") ==
          "und");
    // Belarusian і alone is not Ukrainian; ў names be.
    check(ScriptLang("\xD0\xBC\xD1\x96\xD0\xBD\xD1\x81"
                     "\xD0\xBA \xD1\x96 \xD0\xB2\xD1\x96"
                     "\xD1\x86\xD0\xB5\xD0\xB1\xD1\x81"
                     "\xD0\xBA") == "und");
    check(ScriptLang("\xD1\x9E\xD1\x9E \xD0\xBC\xD1\x96"
                     "\xD0\xBD\xD1\x81\xD0\xBA") == "be");
    // Probe samples beginning/middle/end speech.
    {
        std::vector<int16_t> pcm(16000 * 30, 500);
        for (int i = 0; i < 16000; i++) pcm[i] = 1000;
        for (int i = 16000 * 14; i < 16000 * 16; i++)
            pcm[i] = 2000;
        for (int i = 16000 * 29; i < 16000 * 30; i++)
            pcm[i] = 3000;
        std::vector<Span> one{{0, 16000 * 30}};
        auto probe = ProbeAudio(pcm, one);
        check(probe.size() == 48000);
        check(probe.size() == 48000 &&
              probe[0] > 0.02f && probe[0] < 0.04f &&
              probe[16000] > 0.05f && probe[16000] < 0.07f &&
              probe[32000] > 0.08f && probe[32000] < 0.10f);
    }
    // Batch W2 items 1/12/15 pure rules.
    {
        int64_t b = 0, e = 0;
        // Utterance straddling the 60s core edge: each
        // window adopts its half, halves touch and merge.
        check(VadClipToCore(16000 * 59, 16000 * 61, 0,
                            16000 * 60, b, e) &&
              b == 16000 * 59 && e == 16000 * 60);
        check(VadClipToCore(16000 * 59, 16000 * 61, 16000 * 60,
                            16000 * 120, b, e) &&
              b == 16000 * 60 && e == 16000 * 61);
        // Segment wholly in the overlap context: rejected.
        check(!VadClipToCore(16000 * 61, 16000 * 62, 0,
                             16000 * 60, b, e));
        check(!VadClipToCore(16000 * 58, 16000 * 59, 16000 * 60,
                             16000 * 120, b, e));
        check(VadClipToCore(100, 200, 0, 16000 * 60, b, e) &&
              b == 100 && e == 200);
        // Fast real repeat in one chunk survives; the same
        // timing across chunks with overlap is a dup; no
        // overlap across chunks is not.
        check(!IsChunkBoundaryDup("ne", 1000, 1200, 3, "ne",
                                  1200, 3));
        check(IsChunkBoundaryDup("ne", 1000, 1300, 3, "ne",
                                 1100, 4));
        check(!IsChunkBoundaryDup("ne", 1000, 1050, 3, "ne",
                                  1200, 4));
        check(!IsChunkBoundaryDup("ne", 1000, 2000, 3, "yo",
                                  1100, 4));
        check(!IsChunkBoundaryDup("ne", 1000, 2000, -1, "ne",
                                  1100, 4));
        // LANGID confirmation.
        check(LangIdConfirmed(0.5, false, false));
        check(LangIdConfirmed(0.9, false, false));
        check(LangIdConfirmed(0.3, true, false));
        check(LangIdConfirmed(0.3, false, true));
        check(!LangIdConfirmed(0.49, false, false));
        check(!LangIdConfirmed(-1, false, false));
    }
    printf("EP_SELFTEST %s\n", ok ? "ok" : "FAIL");
    fflush(stdout);
    return ok ? 0 : 1;
}
static int RunMain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);
    if (argc > 1 && std::wstring(argv[1]) == L"--selftest")
        return RunCohereSelfTest();
    std::wstring modelPath, wavPath, srtPath, vadPath;
    std::string lang = "auto", device = "auto";
    bool listDevices = false;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        bool missingValue = false;
        auto next = [&]() -> std::wstring {
            if (i + 1 >= argc) {
                missingValue = true;
                return L"";
            }
            return argv[++i];
        };
        if (a == L"--list-devices") listDevices = true;
        else if (a == L"--model") modelPath = next();
        else if (a == L"--wav") wavPath = next();
        else if (a == L"--srt") srtPath = next();
        else if (a == L"--vad") vadPath = next();
        else if (a == L"--lang") {
            std::string v = WideToUtf8(next());
            lang = NormalizeLangCode(v);
        }
        else if (a == L"--device") device = WideToUtf8(next());
        else {
            // Unknown arguments are an error, never silently
            // ignored (a typo'd flag used to run with defaults).
            printf("EP_ERROR unknown argument %s\n",
                   WideToUtf8(a).c_str());
            return 1;
        }
        if (missingValue) {
            printf("EP_ERROR missing value for %s\n",
                   WideToUtf8(a).c_str());
            return 1;
        }
    }
    if (device != "auto" && device != "gpu" && device != "cpu") {
        printf("EP_ERROR unknown --device %s\n", device.c_str());
        return 1;
    }
    if (lang.empty() || !ValidLangFormat(lang)) {
        printf("EP_ERROR invalid --lang %s\n", lang.c_str());
        return 1;
    }
    // Batch R3: an explicitly unsupported language falls
    // back before backend init / WAV read / VAD / model
    // load (it used to pay all of that first). Argument
    // errors above keep priority, and --list-devices is
    // unaffected. No EP_DEVICE lines precede the fallback
    // line on this path any more.
    if (!listDevices && !modelPath.empty() &&
        !wavPath.empty() && !srtPath.empty() &&
        lang != "auto" && !IsCohereLang(lang)) {
        printf("EP_FALLBACK_LANG %s\n", lang.c_str());
        fflush(stdout);
        return 3;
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
    std::string wavErr;
    if (!ReadWav16kMono(wavPath, pcm, wavErr)) {
        printf("EP_ERROR %s\n", wavErr.c_str());
        fflush(stdout);
        // Batch Q2: whole-PCM OOM -> main retries with
        // whisper (streams the WAV) instead of failing.
        return wavErr.find("out of memory") !=
                       std::string::npos
                   ? 4
                   : 1;
    }
    // VAD chunking first: silence/music never reaches the ASR model.
    std::vector<Span> chunks;
    int vadSegs = -1;
    if (!vadPath.empty() && VadChunks(vadPath, pcm, chunks, vadSegs)) {
        printf("EP_VAD_SEGMENTS %d\n", vadSegs);
        fflush(stdout);
        if (chunks.empty()) {
            FILE* f = nullptr;
            if ((f = _wfsopen(srtPath.c_str(), L"wb", _SH_DENYNO)) == nullptr) {
                printf("EP_ERROR cannot write srt\n");
                return 1;
            }
            if (fclose(f) != 0) {
                printf("EP_ERROR cannot write srt\n");
                return 1;
            }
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
    if (chunks.empty()) {
        FILE* f = nullptr;
        if ((f = _wfsopen(srtPath.c_str(), L"wb", _SH_DENYNO)) == nullptr) {
            printf("EP_ERROR cannot write srt\n");
            return 1;
        }
        if (fclose(f) != 0) {
            printf("EP_ERROR cannot write srt\n");
            return 1;
        }
        printf("EP_CUES 0\n");
        return 0;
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
        // Contract: NULL on failure; free defensively so the
        // CPU retry never leaks a partial model.
        if (model) {
            transcribe_model_free(model);
            model = nullptr;
        }
        gpu = nullptr;
        lp.backend = TRANSCRIBE_BACKEND_CPU;
        lp.device = nullptr;
        st = transcribe_model_load_file(mp.c_str(), &lp, &model);
    }
    if (st != TRANSCRIBE_OK || !model) {
        printf("EP_ERROR model load %s\n", transcribe_status_string(st));
        if (model) transcribe_model_free(model);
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
        if (sess) transcribe_session_free(sess);
        transcribe_model_free(model);
        return 1;
    }
    auto runAudio = [&](const std::vector<float>& audio,
                        int64_t offMs, int64_t chunkEndMs,
                        const char* runLang,
                        std::vector<Word>& words,
                        std::string& text,
                        std::string& detected,
                        int chunkIndex = -1) -> bool {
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
        int64_t totalMs = (int64_t)pcm.size() * 1000 / 16000;
        int nw = transcribe_n_words(sess);
        for (int i = 0; i < nw; i++) {
            transcribe_word w;
            transcribe_word_init(&w);
            if (transcribe_get_word(sess, i, &w) != TRANSCRIBE_OK ||
                !w.text || !w.text[0])
                continue;
            std::string wordText = SanitizeSrtText(w.text);
            if (wordText.empty()) continue;
            // Clamp word times to this chunk / the audio
            // (batch O2: start capped at the chunk end).
            auto times = ClampChunkWordTimes(
                offMs, chunkEndMs, totalMs, w.t0_ms, w.t1_ms);
            words.push_back(
                {times.first, times.second, wordText, chunkIndex});
        }
        return true;
    };
    auto runChunk = [&](const Span& c, const char* runLang,
                        std::vector<Word>& words, std::string& text,
                        std::string& detected,
                        int chunkIndex = -1) -> bool {
        return runAudio(ToFloat(pcm, c.begin, c.end),
                        c.begin * 1000 / 16000,
                        c.end * 1000 / 16000, runLang, words, text,
                        detected, chunkIndex);
    };
    // Resolve the language: explicit must be one of the 14 (main
    // already falls back to whisper otherwise); auto is detected on
    // the first speech chunk, then every chunk runs with the language
    // specified (auto word timestamps collapse, measured 2026-12-25).
    std::string useLang = lang;
    // (Explicit unsupported language already returned
    // EP_FALLBACK_LANG before backend init -- batch R3.)
    if (lang == "auto") {
        std::string detected;
        double detectedConf = -1;
        int langidChunks = 0;
        // Batch J D8: LANGID over up to 3 spread speech chunks
        // (first/middle/last), p aggregated weighted by chunk
        // length. One short/noisy first chunk used to decide
        // the whole file, confidence unread.
        transcribe_langid_session* lid = nullptr;
        if (transcribe_langid_session_init(model, nullptr, &lid) ==
                TRANSCRIBE_OK && lid) {
            std::vector<size_t> picks;
            picks.push_back(0);
            if (chunks.size() > 2) picks.push_back(chunks.size() / 2);
            if (chunks.size() > 1) picks.push_back(chunks.size() - 1);
            std::vector<std::pair<std::string, double>> votes;
            double totalWeight = 0;
            for (size_t pick : picks) {
                // Batch K A14: short chunks are combined
                // into one sample instead of skipped.
                auto audio = LangIdSample(pcm, chunks, pick);
                if (audio.size() < 4000) continue;  // <0.25s
                if (transcribe_langid_run(lid, audio.data(),
                                          (int)audio.size(),
                                          nullptr) != TRANSCRIBE_OK)
                    continue;
                double weight = (double)audio.size() / 16000.0;
                bool any = false;
                for (int i = 0; i < 5; i++) {
                    transcribe_langid_candidate cand;
                    transcribe_langid_candidate_init(&cand);
                    if (transcribe_langid_get_candidate(
                            lid, i, &cand) != TRANSCRIBE_OK ||
                        !cand.code)
                        break;
                    std::string code = CanonicalLangAlias(
                        NormalizeLangCode(cand.code));
                    if (!ValidLangFormat(code) || code == "auto")
                        continue;
                    // Batch N3: NaN p became full weight via
                    // std::min(1.0f, NaN) == 1.0f.
                    if (!std::isfinite(cand.p) ||
                        !std::isfinite(weight))
                        continue;
                    double add = weight *
                                 std::max(0.0f, std::min(1.0f, cand.p));
                    bool found = false;
                    for (auto& v : votes)
                        if (v.first == code) {
                            v.second += add;
                            found = true;
                        }
                    if (!found) votes.push_back({code, add});
                    any = true;
                }
                if (any) {
                    langidChunks++;
                    totalWeight += weight;
                }
            }
            transcribe_langid_session_free(lid);
            if (!votes.empty() && totalWeight > 0) {
                auto best = std::max_element(
                    votes.begin(), votes.end(),
                    [](const auto& a, const auto& b) {
                        return a.second < b.second;
                    });
                detected = best->first;
                detectedConf = best->second / totalWeight;
            }
        } else if (lid) {
            // Failure contract is *out_session=NULL; free a
            // non-NULL partial defensively.
            transcribe_langid_session_free(lid);
        }
        if (!detected.empty())
            printf("EP_LANGID %s p=%.3f chunks=%d\n",
                   detected.c_str(), detectedConf, langidChunks);
        fflush(stdout);
        // Low confidence: cross-check with a probe transcription
        // + script guess before committing (or falling back).
        std::vector<Word> probeWords;
        std::string probeText, probeDetected;
        bool needProbe = detected.empty() || detectedConf < 0.5;
        std::string probeLang, scriptLang;
        // Batch R3: probe runs on speech-only audio (word
        // times are not used from the probe).
        std::vector<float> probeAudio = ProbeAudio(pcm, chunks);
        if (needProbe && !probeAudio.empty() &&
            runAudio(probeAudio, 0,
                     (int64_t)probeAudio.size() * 1000 / 16000,
                     nullptr, probeWords, probeText,
                     probeDetected)) {
            scriptLang = ScriptLang(probeText);
            probeLang = !probeDetected.empty()
                            ? CanonicalLangAlias(
                                  NormalizeLangCode(probeDetected))
                            : scriptLang;
            if (!ValidLangFormat(probeLang)) probeLang.clear();
            if (!ValidLangFormat(scriptLang)) scriptLang.clear();
        }
        // Batch T3 item 5: an "und" script (Arabic /
        // Devanagari) is not a decision: LANGID keeps
        // deciding (real ar/hi still runs when LANGID
        // names it); with no LANGID result the und probe
        // falls through to the whisper-auto fallback.
        std::string scriptDecision =
            scriptLang == "und" ? "" : scriptLang;
        if (!scriptDecision.empty() &&
            !IsCohereLang(scriptDecision) &&
            (detected.empty() || detectedConf < 0.5 ||
             scriptDecision == detected)) {
            // Batch K A14: an unambiguous unsupported script
            // (Cyrillic/Thai/Hebrew/...) beats a low-confidence
            // LANGID guess; whisper fallback below.
            detected = scriptDecision;
            if (detectedConf < 0) detectedConf = 1.0;
        } else if (detected.empty()) {
            detected = probeLang;
        } else if (detectedConf < 0.5 && !probeLang.empty() &&
                   probeLang != detected) {
            // Disagreement at low confidence: trust the
            // unambiguous script/probe result when it names a
            // supported language; otherwise keep LANGID only
            // if supported, else stay auto (Latin) instead of
            // forcing a wrong whisper fallback language.
            if (IsCohereLang(probeLang))
                detected = probeLang;
            else if (!IsCohereLang(detected))
                detected.clear();
        }
        // Batch W2 item 15: low-confidence LANGID naming a
        // SUPPORTED language was still forced when the
        // probe disagreed or produced nothing. Without
        // confirmation, fall back to whisper auto-detect.
        if (!detected.empty() && IsCohereLang(detected) &&
            detectedConf >= 0 &&
            !LangIdConfirmed(detectedConf,
                             probeLang == detected,
                             scriptDecision == detected)) {
            printf("EP_FALLBACK_LANG und\n");
            fflush(stdout);
            transcribe_session_free(sess);
            transcribe_model_free(model);
            return 3;
        }
        if (!detected.empty() && !IsCohereLang(detected)) {
            // Unsupported language: whisper fallback only when
            // the decision is confident or probe-confirmed.
            if (detectedConf >= 0.5 || probeLang == detected ||
                scriptDecision == detected ||
                detectedConf < 0) {
                printf("EP_FALLBACK_LANG %s\n", detected.c_str());
                transcribe_session_free(sess);
                transcribe_model_free(model);
                return 3;
            }
            detected.clear();  // low-confidence: run auto
        }
        if (detected.empty()) {
            // Batch K A14: language indeterminate after
            // LANGID + probe. Running Cohere in auto mode
            // for the whole file was the garbage path;
            // fall back to whisper, which auto-detects.
            printf("EP_FALLBACK_LANG und\n");
            transcribe_session_free(sess);
            transcribe_model_free(model);
            return 3;
        }
        useLang = detected;
        printf("EP_DETECTED_LANG %s\n",
               useLang.empty() ? "auto" : useLang.c_str());
        fflush(stdout);
    } else {
        printf("EP_DETECTED_LANG %s\n", useLang.c_str());
        fflush(stdout);
    }
    std::vector<Word> all;
    int failedChunks = 0;
    for (size_t i = 0; i < chunks.size(); i++) {
        std::vector<Word> words;
        std::string text, detected;
        bool ok = runChunk(chunks[i],
                           useLang.empty() ? nullptr : useLang.c_str(),
                           words, text, detected, (int)i);
        if (!ok) {
            // Batch W2 item 5: one failed chunk must not
            // discard every other chunk. Skip it, keep the
            // rest as a partial SRT, and report the loss;
            // only a total failure is an engine error.
            failedChunks++;
            printf("EP_CHUNK_FAILED %zu %zu\n", i + 1,
                   chunks.size());
            fflush(stdout);
            printf("EP_PROGRESS %zu %zu %lld\n", i + 1,
                   chunks.size(),
                   (long long)(chunks[i].end * 1000 / 16000));
            fflush(stdout);
            continue;
        }
        std::string cleanText = SanitizeSrtText(text);
        if (words.empty() && !cleanText.empty()) {
            // No word timing (should not happen with a specified
            // language): one cue spanning the chunk.
            all.push_back({chunks[i].begin * 1000 / 16000,
                           chunks[i].end * 1000 / 16000,
                           cleanText, (int)i});
        } else {
            all.insert(all.end(), words.begin(), words.end());
        }
        printf("EP_PROGRESS %zu %zu %lld\n", i + 1, chunks.size(),
               (long long)(chunks[i].end * 1000 / 16000));
        fflush(stdout);
    }
    transcribe_session_free(sess);
    transcribe_model_free(model);
    if (failedChunks > 0 &&
        failedChunks >= (int)chunks.size()) {
        // Every chunk failed: engine error, no partial SRT
        // masquerading as an empty-but-successful result.
        printf("EP_ERROR all %d chunks failed\n", failedChunks);
        fflush(stdout);
        return 1;
    }
    if (failedChunks > 0)
        printf("EP_PARTIAL_CHUNKS %d %zu\n", failedChunks,
               chunks.size());
    // Batch F C11: sort by time and drop overlap duplicates
    // (same text, overlapping/near-identical timing -- chunk
    // boundary repeats).
    std::sort(all.begin(), all.end(),
              [](const Word& a, const Word& b) {
                  return a.t0 < b.t0;
              });
    {
        std::vector<Word> dedup;
        for (auto& w : all) {
            if (w.t0 < 0) w.t0 = 0;
            if (w.t1 < w.t0) w.t1 = w.t0;
            bool dup = false;
            for (size_t k = dedup.size();
                 k > 0 && dedup[k - 1].t0 >= w.t0 - 1000; k--) {
                const Word& prev = dedup[k - 1];
                if (IsChunkBoundaryDup(prev.text, prev.t0,
                                       prev.t1, prev.chunk,
                                       w.text, w.t0, w.chunk)) {
                    dup = true;
                    break;
                }
            }
            if (!dup) dedup.push_back(w);
        }
        all.swap(dedup);
    }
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
    if ((f = _wfsopen(srtPath.c_str(), L"wb", _SH_DENYNO)) == nullptr) {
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

int wmain(int argc, wchar_t** argv) {
    // A multi-hour WAV (pcm + VAD windows + words) can exhaust
    // memory; report it as a machine-readable EP_ERROR instead
    // of dying with an unhandled bad_alloc (main then shows a
    // bare engine exit code with no reason).
    try {
        return RunMain(argc, argv);
    } catch (const std::bad_alloc&) {
        printf("EP_ERROR out of memory (file too long?)\n");
        fflush(stdout);
        return 4;  // batch Q2: whisper fallback in main
    } catch (const std::exception& e) {
        printf("EP_ERROR exception %s\n", e.what());
        fflush(stdout);
        return 1;
    }
}
