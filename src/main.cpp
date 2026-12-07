#include "args.h"
#include "config.h"
#include "decoderprocess.h"
#include "logger.h"
#include "rs92ephemeris.h"
#include "scanbackoff.h"
#include "telemetryparser.h"
#include "uploader.h"
#include "udpout.h"
#include "velocityfill.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <mutex>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <utility>
#include <unistd.h>
#include <sys/stat.h>

static std::atomic<bool> g_shutdown{false};
static std::string g_base_dir = ".";
static std::mutex g_powers_mutex;
static std::atomic<unsigned int> g_scan_ssrc_sequence{0};
static ScanBackoff g_scan_backoff;

static bool startsWith(const std::string& s, const std::string& prefix) {
    return s.rfind(prefix, 0) == 0;
}

static bool containsJsonObject(const std::string& line) {
    return line.find('{') != std::string::npos && line.find('}') != std::string::npos;
}

static bool shouldLogDecoderLine(const std::string& line, bool decoder_debug) {
    if (decoder_debug) return true;
    if (containsJsonObject(line)) return true;
    if (startsWith(line, "[pipeline]")) return true;
    if (startsWith(line, "IF:")) return true;
    if (startsWith(line, "dec:")) return true;
    return false;
}

static void handleSignal(int) {
    g_shutdown = true;
}

static std::string safeLogFilename(std::string serial) {
    std::string out;
    for (unsigned char c : serial) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.empty()) out = "unknown";
    return out;
}

static void appendDecoderJsonLog(const TelemetryFrame& frame) {
    if (frame.raw_line.empty() || !containsJsonObject(frame.raw_line) || frame.serial.empty()) return;

    std::filesystem::path dir = std::filesystem::path(g_base_dir) / "logs" / "sondes";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return;

    std::string line = frame.raw_line;
    const auto brace = line.find('{');
    if (brace != std::string::npos) {
        std::ostringstream field;
        field << "\"wsrx_frequency\":" << std::fixed << std::setprecision(3) << frame.frequency_mhz << ",";
        line.insert(brace + 1, field.str());
    }

    std::filesystem::path file = dir / (safeLogFilename(frame.serial) + ".json");
    std::ofstream out(file, std::ios::app);
    if (!out) return;
    out << line << '\n';
}

static constexpr auto kSondeLogMaxAge = std::chrono::hours(24);
static constexpr auto kSondeLogCleanupInterval = std::chrono::minutes(10);

static void cleanupOldSondeLogs(Logger& log) {
    const std::filesystem::path dir = std::filesystem::path(g_base_dir) / "logs" / "sondes";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;

    const auto now = std::filesystem::file_time_type::clock::now();
    size_t removed = 0;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        std::error_code fec;
        if (!entry.is_regular_file(fec) || entry.path().extension() != ".json") continue;
        const auto mtime = std::filesystem::last_write_time(entry.path(), fec);
        if (fec) continue;
        if (now - mtime > kSondeLogMaxAge) {
            if (std::filesystem::remove(entry.path(), fec) && !fec) {
                ++removed;
            } else if (fec) {
                log.warn("could not delete old sonde log " + entry.path().string() + ": " + fec.message());
            }
        }
    }
    if (removed > 0) {
        log.info("deleted " + std::to_string(removed) + " sonde log(s) older than 24h");
    }
}

static constexpr auto kTempFileMaxAge = std::chrono::minutes(10);

static bool isWsrxTempFile(const std::string& name) {
    auto endsWith = [&name](const std::string& suffix) {
        return name.size() >= suffix.size() &&
               name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
    };
    if (startsWith(name, "wsrx-ka9q-")) return endsWith(".sh");
    if (startsWith(name, "wsrx_power_") || startsWith(name, "wsrx_live_power_")) {
        return endsWith(".csv") || endsWith(".err");
    }
    return false;
}

static void cleanupOldTempFiles(Logger& log) {
    const std::filesystem::path dir = "/tmp";
    std::error_code ec;
    const auto now = std::filesystem::file_time_type::clock::now();
    size_t removed = 0;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& entry = *it;
        if (!isWsrxTempFile(entry.path().filename().string())) continue;
        std::error_code fec;
        if (!std::filesystem::is_regular_file(entry.symlink_status(fec)) || fec) continue;
        const auto mtime = std::filesystem::last_write_time(entry.path(), fec);
        if (fec || now - mtime <= kTempFileMaxAge) continue;
        if (std::filesystem::remove(entry.path(), fec) && !fec) ++removed;
    }
    if (removed > 0) {
        log.info("deleted " + std::to_string(removed) + " old temporary file(s) from /tmp");
    }
}

static constexpr auto kLogTruncateInterval = std::chrono::hours(12);

static void truncateLogsIfDue(Logger& log) {
    const std::filesystem::path dir = std::filesystem::path(g_base_dir) / "logs";
    const std::filesystem::path marker = dir / ".logs_cleared";
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) return;

    const auto now = std::filesystem::file_time_type::clock::now();
    if (!std::filesystem::exists(marker, ec)) {
        std::ofstream(marker, std::ios::trunc);
        return;
    }
    const auto last = std::filesystem::last_write_time(marker, ec);
    if (ec || now - last < kLogTruncateInterval) return;

    for (const char* name : {"wsrx.log", "wsrx-web.log"}) {
        const std::filesystem::path file = dir / name;
        std::error_code fec;
        if (!std::filesystem::exists(file, fec)) continue;
        std::filesystem::resize_file(file, 0, fec);
        if (fec) log.warn("could not clear " + file.string() + ": " + fec.message());
    }
    std::filesystem::last_write_time(marker, now, ec);
    log.info("wsrx.log and wsrx-web.log cleared (every 12h)");
}

static bool fileExists(const std::string& path) {
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}

static constexpr auto kStationCheckInterval = std::chrono::seconds(2);

struct ConfigStamp {
    std::filesystem::file_time_type mtime{};
    std::uintmax_t size = 0;
    bool operator==(const ConfigStamp& other) const { return mtime == other.mtime && size == other.size; }
};

static bool readConfigStamp(const std::string& path, ConfigStamp& stamp) {
    std::error_code ec;
    stamp.mtime = std::filesystem::last_write_time(path, ec);
    if (ec) return false;
    stamp.size = std::filesystem::file_size(path, ec);
    return !ec;
}

struct StationWatch {
    StationLocation current;
    ConfigStamp applied;
    ConfigStamp failed;
    bool warned = false;
    std::chrono::steady_clock::time_point last_check{};
};

static void followStationPosition(StationWatch& watch, const Args& args, const std::string& config_path,
                                  Uploader& uploader, UdpSender& udp_sender, Logger& log) {
    const auto now = std::chrono::steady_clock::now();
    if (now - watch.last_check < kStationCheckInterval) return;
    watch.last_check = now;

    ConfigStamp stamp;
    if (!readConfigStamp(config_path, stamp) || stamp == watch.applied) return;

    StationLocation station;
    try {
        station = Config::loadStation(args, config_path);
    } catch (const std::exception& e) {
        if (!(stamp == watch.failed)) {
            watch.failed = stamp;
            watch.warned = false;
        } else if (!watch.warned) {
            log.warn(std::string("config.ini: station position not applied: ") + e.what());
            watch.warned = true;
        }
        return;
    }
    watch.applied = stamp;
    if (station.lat == watch.current.lat && station.lon == watch.current.lon && station.alt_m == watch.current.alt_m) return;
    watch.current = station;
    uploader.setStationLocation(station);
    udp_sender.setStationLocation(station);
}

static std::string shellQuote(const std::string& value) {
    std::string out = "'";
    for (char c : value) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

static std::string joinPath(const std::string& dir, const std::string& file) {
    if (dir.empty()) return file;
    if (dir.back() == '/') return dir + file;
    return dir + "/" + file;
}

static long long freqHz(double mhz) {
    return static_cast<long long>(std::llround(mhz * 1000000.0));
}

static std::string ka9qSsrc(double mhz, int suffix = 1) {
    long long khz = static_cast<long long>(std::llround(freqHz(mhz) / 1000.0));
    std::ostringstream oss;
    oss << khz;
    if (suffix < 10) oss << '0';
    oss << suffix;
    return oss.str();
}

static std::string buildKa9qTuneCommandFor(const Config& cfg, double frequency_mhz, const std::string& ssrc, int timeout_sec) {
    long long hz = freqHz(frequency_mhz);
    std::ostringstream cmd;
    cmd << "timeout " << timeout_sec << " tune "
        << "--samprate " << cfg.sample_rate << " "
        << "--mode iq "
        << "--low " << cfg.ka9q_low_hz << " --high " << cfg.ka9q_high_hz << " "
        << "--frequency " << hz << " "
        << "--ssrc " << ssrc << " "
        << "--radio " << shellQuote(cfg.ka9q_radio);
    return cmd.str();
}

static std::string buildKa9qTuneCommand(const Config& cfg) {
    return buildKa9qTuneCommandFor(cfg, cfg.frequency_mhz, ka9qSsrc(cfg.frequency_mhz, 1), 5);
}

static void closeKa9qSsrc(const Config& cfg, const std::string& ssrc, Logger& log) {
    std::ostringstream cmd;
    cmd << "timeout 5 tune --samprate " << cfg.sample_rate << " --mode iq "
        << "--frequency 0 "
        << "--ssrc " << ssrc << " "
        << "--radio " << shellQuote(cfg.ka9q_radio)
        << " >/dev/null 2>&1";
    log.debug("closing KA9Q channel: " + cmd.str());

    const int rc = std::system(cmd.str().c_str());
    if (rc != 0 && cfg.verbose) {
        log.debug(
            "closing KA9Q channel failed for SSRC " +
            ssrc +
            ", rc=" +
            std::to_string(rc)
        );
    }

}

static void closeKa9qChannel(const Config& cfg, Logger& log) {
    closeKa9qSsrc(cfg, ka9qSsrc(cfg.frequency_mhz, 1), log);
}

static std::string expandDecoderArgs(std::string args, const Config& cfg) {
    auto replaceAll = [](std::string& text, const std::string& key, const std::string& value) {
        size_t pos = 0;
        while ((pos = text.find(key, pos)) != std::string::npos) {
            text.replace(pos, key.size(), value);
            pos += value.size();
        }
    };
    replaceAll(args, "{iq_offset}", std::to_string(cfg.iq_offset_hz));
    replaceAll(args, "{sample_rate}", std::to_string(cfg.sample_rate));
    replaceAll(args, "{frequency_hz}", std::to_string(static_cast<long long>(cfg.frequency_mhz * 1e6 + 0.5)));
    return args;
}

static std::string makeTempKa9qScript(const Config& cfg, const std::string& decoder_cmd, const std::string& decoder_label, const std::string& decoder_args) {
    long long hz = freqHz(cfg.frequency_mhz);
    std::string ssrc = ka9qSsrc(cfg.frequency_mhz, 1);

    char tmpl[] = "/tmp/wsrx-ka9q-XXXXXX.sh";
    int fd = mkstemps(tmpl, 3);
    if (fd < 0) {
        throw std::runtime_error("Could not create temporary KA9Q pipeline script");
    }
    close(fd);

    std::ofstream script(tmpl, std::ios::trunc);
    if (!script) {
        throw std::runtime_error("Could not write temporary KA9Q pipeline script");
    }

    script << "#!/bin/sh\n"
           << "set -u\n"
           << "echo '[pipeline] opening KA9Q channel ssrc=" << ssrc
           << " freq_hz=" << hz
           << " low=" << cfg.ka9q_low_hz
           << " high=" << cfg.ka9q_high_hz
           << " sample_rate=" << cfg.sample_rate << "' >&2\n"
           << buildKa9qTuneCommand(cfg) << " 2>&1\n"
           << "echo '[pipeline] starting pcmrecord -> " << decoder_label << " JSON raw IQ' >&2\n"
           << "echo '[pipeline] " << decoder_label << " options: " << decoder_args << "' >&2\n"
           << "if command -v stdbuf >/dev/null 2>&1; then DEC_PREFIX='stdbuf -oL'; else DEC_PREFIX=''; fi\n";

    script << "pcmrecord --ssrc " << ssrc
           << " --catmode --raw " << shellQuote(cfg.ka9q_pcm)
           << " | $DEC_PREFIX " << shellQuote(decoder_cmd) << " " << decoder_args << "\n";

    script.close();
    chmod(tmpl, 0700);
    return tmpl;
}

static std::string buildKa9qDecoderPipeline(const Config& cfg, const std::string& decoder_cmd, const std::string& decoder_label, const std::string& decoder_args) {
    std::string script = makeTempKa9qScript(cfg, decoder_cmd, decoder_label, decoder_args);
    return "/bin/sh " + shellQuote(script);
}

static std::string executableDir(const char* argv0) {
    std::error_code ec;
    std::filesystem::path exe_path;
#ifdef __linux__
    char buf[4096];
    ssize_t len = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        exe_path = std::filesystem::path(buf);
    }
#endif
    if (exe_path.empty()) exe_path = std::filesystem::absolute(argv0, ec);
    if (exe_path.empty()) return ".";
    return exe_path.parent_path().string();
}

static bool isAbsolutePath(const std::string& path) {
    return std::filesystem::path(path).is_absolute();
}

static std::string resolveRelativeToBaseDir(const std::string& path) {
    if (path.empty() || isAbsolutePath(path)) return path;
    return (std::filesystem::path(g_base_dir) / path).string();
}

static void applyRuntimeDefaults(Config& cfg) {
    if (cfg.decoder_dir.empty()) cfg.decoder_dir = "decoder";
    cfg.decoder_dir = resolveRelativeToBaseDir(cfg.decoder_dir);
    if (!cfg.rs92_ephemeris_file.empty()) {
        cfg.rs92_ephemeris_file = resolveRelativeToBaseDir(cfg.rs92_ephemeris_file);
    }
    if (cfg.rs92_ephemeris_dir.empty()) cfg.rs92_ephemeris_dir = "ephemeris";
    cfg.rs92_ephemeris_dir = resolveRelativeToBaseDir(cfg.rs92_ephemeris_dir);
}

static std::string lowerCopy(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static std::string normalizeDecoderName(const std::string& decoder) {
    std::string d = lowerCopy(decoder);
    if (d.find("imet5") != std::string::npos) return "imet54";
    if (d.find("rs41") != std::string::npos) return "rs41";
    if (d.find("dfm") != std::string::npos) return "dfm";
    if (d.find("m10") != std::string::npos) return "m10";
    if (d.find("m20") != std::string::npos) return "m20";
    if (d.find("imet") != std::string::npos) return "imet";
    if (d.find("meisei") != std::string::npos) return "meisei";
    if (d.find("c34c50") != std::string::npos) return "c34c50";
    if (d.find("s1") != std::string::npos) return "s1";
    if (d.find("rs92") != std::string::npos) return "rs92";
    if (d.find("lms6") != std::string::npos) return "lms6";
    if (d.find("rd94") != std::string::npos || d.find("rd41") != std::string::npos ||
        d.find("dropsonde") != std::string::npos) return "dropsonde";
    if (d.find("mts01") != std::string::npos) return "mts01";
    if (d.find("mrz") != std::string::npos || d.find("mp3h1") != std::string::npos) return "mrz";
    if (d.find("cf06") != std::string::npos || d.find("ht03") != std::string::npos ||
        d.find("cf6") != std::string::npos || d.find("gth") != std::string::npos) return "cf06ht03";
    return d;
}

static std::string decoderLabel(const std::string& decoder) {
    std::string d = normalizeDecoderName(decoder);
    if (d == "rs41") return "RS41";
    if (d == "dfm") return "DFM";
    if (d == "m10") return "M10";
    if (d == "m20") return "M20";
    if (d == "imet") return "IMET";
    if (d == "imet54") return "IMET54";
    if (d == "meisei") return "IMS100";
    if (d == "c34c50") return "c34c50";
    if (d == "rs92") return "RS92";
    if (d == "lms6") return "LMS6";
    if (d == "s1") return "S1";
    if (d == "dropsonde") return "RD94RD41";
    if (d == "mrz") return "MRZ";
    if (d == "mts01") return "MTS01";
    if (d == "cf06ht03") return "CF6GTH";
    return decoder;
}

static void validateRequiredDecoderFiles(const Config& cfg) {
    const std::vector<std::string> required = {
        "rs41mod",
        "rs92mod",
        "lms6Xmod",
        "dfm09mod",
        "m10m20mod",
        "imet4iq",
        "imet54mod",
        "meisei100mod",
        "c50iq",
        "windsondmod",
        "rd94rd41drop",
        "mp3h1mod",
        "mts01mod",
        "cf06ht03mod",
        "dft_detect"
    };

    for (const auto& file : required) {
        const std::string path = joinPath(cfg.decoder_dir, file);
        if (!fileExists(path)) {
            throw std::runtime_error("Required decoder file missing: " + path + " (decoder_dir=" + cfg.decoder_dir + ")");
        }
    }

    if (!cfg.rs92_ephemeris_file.empty() && !fileExists(cfg.rs92_ephemeris_file)) {
        throw std::runtime_error("decoder.rs92_ephemeris_file is set but not found: " + cfg.rs92_ephemeris_file +
                                  " (config.ini). Remove it to let wsrx auto-download RS92 ephemeris data instead.");
    }
}

static std::string decoderCommandPath(const Config& cfg, const std::string& decoder) {
    std::string d = normalizeDecoderName(decoder);
    if (d == "rs41") return joinPath(cfg.decoder_dir, "rs41mod");
    if (d == "rs92") return joinPath(cfg.decoder_dir, "rs92mod");
    if (d == "lms6") return joinPath(cfg.decoder_dir, "lms6Xmod");
    if (d == "dfm") return joinPath(cfg.decoder_dir, "dfm09mod");
    if (d == "m10") return joinPath(cfg.decoder_dir, "m10m20mod");
    if (d == "m20") return joinPath(cfg.decoder_dir, "m10m20mod");
    if (d == "imet") return joinPath(cfg.decoder_dir, "imet4iq");
    if (d == "imet54") return joinPath(cfg.decoder_dir, "imet54mod");
    if (d == "meisei") return joinPath(cfg.decoder_dir, "meisei100mod");
    if (d == "c34c50") return joinPath(cfg.decoder_dir, "c50iq");
    if (d == "s1") return joinPath(cfg.decoder_dir, "windsondmod");
    if (d == "dropsonde") return joinPath(cfg.decoder_dir, "rd94rd41drop");
    if (d == "mrz") return joinPath(cfg.decoder_dir, "mp3h1mod");
    if (d == "mts01") return joinPath(cfg.decoder_dir, "mts01mod");
    if (d == "cf06ht03") return joinPath(cfg.decoder_dir, "cf06ht03mod");
    throw std::runtime_error("Unsupported decoder: " + decoder);
}

static std::string decoderArgsFor(const Config& cfg, const std::string& decoder) {
    std::string d = normalizeDecoderName(decoder);
    if (d == "rs41") return expandDecoderArgs("--ecc2 --crc -vx --ptu --json --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "rs92") {
        return expandDecoderArgs(
            "--ecc2 --crc -vx --ptu --json -e " + shellQuote(cfg.rs92_ephemeris_file) +
                " --IQ {iq_offset} - {sample_rate} 16",
            cfg);
    }
    if (d == "lms6") return expandDecoderArgs("--json --vit2 --lpIQ --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "dfm") return expandDecoderArgs("-i -vv --ecc --json --dist --ptu --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "m10") return expandDecoderArgs("-vv --ptu --json --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "m20") return expandDecoderArgs(" -vv --ptu --json --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "imet") return expandDecoderArgs("--json --iq {iq_offset} - {sample_rate} 16", cfg);
    if (d == "imet54") return expandDecoderArgs("--json --ptu --lpIQ --dc --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "meisei") return expandDecoderArgs("--json --dc --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "c34c50") return expandDecoderArgs("--json --ptu --xor-auto --lpIQ --dc --iq {iq_offset} - {sample_rate} 16", cfg);
    if (d == "s1") return expandDecoderArgs("--iq --samplerate {sample_rate} --json --frequency {frequency_hz}", cfg);
    if (d == "dropsonde") return expandDecoderArgs("--json --iq0 --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "mrz") return expandDecoderArgs("--lpIQ --ptu --json --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "mts01") return expandDecoderArgs("--json --lpIQ --dc --IQ {iq_offset} - {sample_rate} 16", cfg);
    if (d == "cf06ht03") return expandDecoderArgs("--ecc2 --json --lpIQ --dc --IQ {iq_offset} - {sample_rate} 16", cfg);
    throw std::runtime_error("Unsupported decoder: " + decoder);
}

static std::string buildDecoderCommand(const Config& cfg) {
    const std::string decoder_name = normalizeDecoderName(cfg.decoder);
    const std::string label = decoderLabel(decoder_name);
    const std::string cmd_path = decoderCommandPath(cfg, decoder_name);

    if (!fileExists(cmd_path)) {
        throw std::runtime_error(label + " decoder not found: " + cmd_path + " (expected in decoder/ next to wsrx)");
    }

    const std::string args = decoderArgsFor(cfg, decoder_name);
    return buildKa9qDecoderPipeline(cfg, cmd_path, label, args);
}

struct ScanDetection {
    double frequency_mhz = 0.0;
    std::string sonde_type;
    double offset_hz = 0.0;
    double score = NAN;
};

static std::optional<ScanDetection> parseDftDetectOutput(const std::string& output, double frequency_mhz) {
    if (output.empty()) return std::nullopt;

    std::string first_line;
    std::istringstream iss(output);
    std::getline(iss, first_line);
    while (!first_line.empty() && (first_line.back() == '\n' || first_line.back() == '\r')) first_line.pop_back();
    if (first_line.empty()) return std::nullopt;

    ScanDetection det;
    det.frequency_mhz = frequency_mhz;

    const std::vector<std::string> known = {"RS41", "RS92", "DFM", "M10", "M20", "IMET5", "IMET", "LMS6", "MEISEI", "MRZ", "MTS01", "S1", "RD94RD41", "CF6GTH", "C34C50"};
    for (const auto& k : known) {
        if (first_line.find(k) != std::string::npos) {
            det.sonde_type = k;
            break;
        }
    }
    if (det.sonde_type.empty()) return std::nullopt;

    std::smatch m;
    static const std::regex score_re(R"(:\s*([+-]?[0-9]+(?:\.[0-9]+)?))");
    if (std::regex_search(first_line, m, score_re)) {
        det.score = std::stod(m[1].str());
    }

    static const std::regex offset_re(R"(,\s*([+-]?[0-9]+(?:\.[0-9]+)?)\s*Hz)", std::regex_constants::icase);
    if (std::regex_search(first_line, m, offset_re)) {
        det.offset_hz = std::stod(m[1].str());
    }

    return det;
}

struct SpectrumBin {
    double frequency_hz = 0.0;
    double power_db = 0.0;
};

static std::vector<std::string> splitCsvLine(const std::string& line, size_t maxsplit = 0) {
    std::vector<std::string> out;
    std::string cur;
    size_t splits = 0;
    for (char c : line) {
        if (c == ',' && (maxsplit == 0 || splits < maxsplit)) {
            out.push_back(cur);
            cur.clear();
            ++splits;
        } else {
            cur.push_back(c);
        }
    }
    out.push_back(cur);
    return out;
}

static std::vector<SpectrumBin> readKa9qPowerCsv(const std::string& path, Logger& log) {
    std::vector<SpectrumBin> bins;
    std::ifstream in(path);
    if (!in) return bins;

    std::string line;
    bool first_line = true;
    while (std::getline(in, line)) {
        if (line.empty()) continue;

        if (first_line) {
            first_line = false;
            if (line.find("start") != std::string::npos || line.find("freq") != std::string::npos) continue;
        }

        auto fields = splitCsvLine(line, 5);
        if (fields.size() < 6) continue;

        try {
            double start_hz = std::stod(fields[1]);
            double stop_hz = std::stod(fields[2]);
            int n_samples = std::stoi(fields[4]);
            auto samples = splitCsvLine(fields[5]);
            if (n_samples <= 0 || samples.empty()) continue;

            const size_t n = samples.size();
            for (size_t i = 0; i < n; ++i) {
                std::string v = samples[i];
                if (v.empty()) continue;
                double pwr = std::stod(v);
                if (!std::isfinite(pwr)) continue;
                double f_hz = (n > 1) ? start_hz + (stop_hz - start_hz) * static_cast<double>(i) / static_cast<double>(n - 1) : start_hz;
                bins.push_back({f_hz, pwr});
            }
        } catch (const std::exception& e) {
            log.debug(std::string("scan power CSV parse skipped line: ") + e.what());
            continue;
        }
    }

    return bins;
}

static std::vector<SpectrumBin> mergeDuplicateFrequencyBins(std::vector<SpectrumBin> bins, double tolerance_hz) {
    if (bins.size() < 2 || tolerance_hz <= 0.0) return bins;

    std::sort(bins.begin(), bins.end(), [](const SpectrumBin& a, const SpectrumBin& b) {
        return a.frequency_hz < b.frequency_hz;
    });

    std::vector<SpectrumBin> merged;
    merged.reserve(bins.size());

    std::vector<double> group_linear;
    double group_freq_sum = 0.0;
    auto flush = [&]() {
        if (group_linear.empty()) return;
        double power_sum = 0.0;
        for (double p_db : group_linear) power_sum += std::pow(10.0, p_db / 10.0);
        const double mean_power_db = 10.0 * std::log10(power_sum / static_cast<double>(group_linear.size()));
        merged.push_back({group_freq_sum / static_cast<double>(group_linear.size()), mean_power_db});
        group_linear.clear();
        group_freq_sum = 0.0;
    };

    double group_anchor_hz = 0.0;
    for (const auto& b : bins) {
        if (!group_linear.empty() && std::fabs(group_anchor_hz - b.frequency_hz) > tolerance_hz) flush();
        if (group_linear.empty()) group_anchor_hz = b.frequency_hz;
        group_freq_sum += b.frequency_hz;
        group_linear.push_back(b.power_db);
    }
    flush();

    return merged;
}

static double medianPower(std::vector<SpectrumBin> bins) {
    if (bins.empty()) return NAN;
    std::vector<double> values;
    values.reserve(bins.size());
    for (const auto& b : bins) values.push_back(b.power_db);
    std::sort(values.begin(), values.end());
    const size_t mid = values.size() / 2;
    if (values.size() % 2) return values[mid];
    return (values[mid - 1] + values[mid]) / 2.0;
}

static double estimatePeakWidthHz(const std::vector<SpectrumBin>& spectrum, size_t peak_idx, double trigger_db) {
    if (spectrum.empty() || peak_idx >= spectrum.size()) return 0.0;

    size_t left = peak_idx;
    while (left > 0 && spectrum[left - 1].power_db >= trigger_db) --left;

    size_t right = peak_idx;
    while (right + 1 < spectrum.size() && spectrum[right + 1].power_db >= trigger_db) ++right;

    if (right <= left) {
        if (spectrum.size() >= 2) {
            if (peak_idx > 0) return std::fabs(spectrum[peak_idx].frequency_hz - spectrum[peak_idx - 1].frequency_hz);
            return std::fabs(spectrum[peak_idx + 1].frequency_hz - spectrum[peak_idx].frequency_hz);
        }
        return 0.0;
    }

    return std::fabs(spectrum[right].frequency_hz - spectrum[left].frequency_hz);
}

static constexpr double kScanSmoothMaxWidthHz = 2000.0;

static void smoothNarrowSpikes(std::vector<SpectrumBin>& spectrum, double bin_hz, double max_width_hz) {
    if (spectrum.size() < 3 || bin_hz <= 0.0 || max_width_hz <= 0.0) return;

    int half = static_cast<int>(std::round((max_width_hz / bin_hz) / 2.0));
    if (half < 1) return;

    std::vector<double> smoothed;
    smoothed.reserve(spectrum.size());

    std::vector<double> window;
    for (size_t i = 0; i < spectrum.size(); ++i) {
        size_t lo = (i >= static_cast<size_t>(half)) ? i - static_cast<size_t>(half) : 0;
        size_t hi = std::min(spectrum.size() - 1, i + static_cast<size_t>(half));

        window.clear();
        window.reserve(hi - lo + 1);
        for (size_t j = lo; j <= hi; ++j) window.push_back(spectrum[j].power_db);

        std::nth_element(window.begin(), window.begin() + window.size() / 2, window.end());
        smoothed.push_back(window[window.size() / 2]);
    }

    for (size_t i = 0; i < spectrum.size(); ++i) spectrum[i].power_db = smoothed[i];
}

static void writeScanSpectrumJson(const std::string& base_dir,
                                  const std::vector<SpectrumBin>& spectrum,
                                  double noise_floor,
                                  double trigger,
                                  const std::vector<size_t>& peak_idx,
                                  bool used_fallback,
                                  Logger& log) {
    if (spectrum.empty()) return;
    try {
        std::filesystem::path data_dir = std::filesystem::path(base_dir) / "data";
        std::error_code ec;
        std::filesystem::create_directories(data_dir, ec);
        const std::filesystem::path tmp_path = data_dir / "scan_spectrum.json.tmp";
        const std::filesystem::path out_path = data_dir / "scan_spectrum.json";

        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out) {
            log.warn("could not write scan spectrum: " + tmp_path.string());
            return;
        }

        std::time_t now = std::time(nullptr);
        char ts[64];
        std::tm tm{};
        gmtime_r(&now, &tm);
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", &tm);

        out << "{\n";
        out << "  \"timestamp\": \"" << ts << "\",\n";
        out << "  \"unix\": " << static_cast<long long>(now) << ",\n";
        out << "  \"noise_floor_db\": " << noise_floor << ",\n";
        out << "  \"trigger_db\": " << trigger << ",\n";
        out << "  \"fallback\": " << (used_fallback ? "true" : "false") << ",\n";
        out << "  \"points\": [";
        for (size_t i = 0; i < spectrum.size(); ++i) {
            if (i) out << ",";
            out << "[" << (spectrum[i].frequency_hz / 1000000.0) << "," << spectrum[i].power_db << "]";
        }
        out << "],\n";
        out << "  \"peaks\": [";
        for (size_t i = 0; i < peak_idx.size(); ++i) {
            if (i) out << ",";
            const auto& b = spectrum[peak_idx[i]];
            out << "[" << (b.frequency_hz / 1000000.0) << "," << b.power_db << "]";
        }
        out << "]\n";
        out << "}\n";
        out.close();
        std::filesystem::rename(tmp_path, out_path, ec);
        if (ec) {
            std::filesystem::remove(out_path, ec);
            std::filesystem::rename(tmp_path, out_path, ec);
        }
        if (ec) log.warn("could not publish scan spectrum: " + out_path.string());
    } catch (const std::exception& e) {
        log.warn(std::string("could not write scan spectrum: ") + e.what());
    }
}

static void writeVersionJson(const std::string& base_dir, Logger& log) {
    try {
        std::filesystem::path data_dir = std::filesystem::path(base_dir) / "data";
        std::error_code ec;
        std::filesystem::create_directories(data_dir, ec);
        const std::filesystem::path tmp_path = data_dir / "version.json.tmp";
        const std::filesystem::path out_path = data_dir / "version.json";

        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out) {
            log.warn("could not write version file: " + tmp_path.string());
            return;
        }

        out << "{\n";
        out << "  \"software\": \"wsrx\",\n";
        out << "  \"version\": \"" << WSRX_VERSION << "\"\n";
        out << "}\n";
        out.close();
        std::filesystem::rename(tmp_path, out_path, ec);
        if (ec) {
            std::filesystem::remove(out_path, ec);
            std::filesystem::rename(tmp_path, out_path, ec);
        }
        if (ec) log.warn("could not publish version file: " + out_path.string());
    } catch (const std::exception& e) {
        log.warn(std::string("could not write version file: ") + e.what());
    }
}

static std::mutex g_blacklist_mutex;
static std::vector<double> g_blacklist_mhz;

static bool isBlacklistedFrequencyHz(const Config& cfg, double frequency_hz) {
    const double width_hz = std::max(0.0, cfg.scan_active_skip_width_khz) * 1000.0;
    std::lock_guard<std::mutex> lock(g_blacklist_mutex);
    for (double mhz : g_blacklist_mhz) {
        if (!std::isfinite(mhz) || mhz <= 0.0) continue;
        if (std::fabs(frequency_hz - mhz * 1000000.0) <= width_hz) return true;
    }
    return false;
}

static bool isBlacklistedFrequencyMhz(const Config& cfg, double frequency_mhz) {
    return isBlacklistedFrequencyHz(cfg, frequency_mhz * 1000000.0);
}
static void writeLiveSpectrumJson(const std::string& base_dir,
                                  const std::vector<SpectrumBin>& spectrum,
                                  double noise_floor,
                                  double trigger,
                                  Logger& log) {
    if (spectrum.empty()) return;
    try {
        std::filesystem::path data_dir = std::filesystem::path(base_dir) / "data";
        std::error_code ec;
        std::filesystem::create_directories(data_dir, ec);
        const std::filesystem::path tmp_path = data_dir / "spectrum_live.json.tmp";
        const std::filesystem::path out_path = data_dir / "spectrum_live.json";
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out) {
            log.warn("could not write live spectrum: " + tmp_path.string());
            return;
        }
        std::time_t now = std::time(nullptr);
        char ts[64];
        std::tm tm{};
        gmtime_r(&now, &tm);
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", &tm);
        out << "{\n";
        out << "  \"timestamp\": \"" << ts << "\",\n";
        out << "  \"unix\": " << static_cast<long long>(now) << ",\n";
        out << "  \"noise_floor_db\": " << noise_floor << ",\n";
        out << "  \"trigger_db\": " << trigger << ",\n";
        out << "  \"points\": [";
        for (size_t i = 0; i < spectrum.size(); ++i) {
            if (i) out << ",";
            out << "[" << (spectrum[i].frequency_hz / 1000000.0) << "," << spectrum[i].power_db << "]";
        }
        out << "],\n";
        out << "  \"source\": \"live\"\n";
        out << "}\n";
        out.close();
        std::filesystem::rename(tmp_path, out_path, ec);
        if (ec) {
            std::filesystem::remove(out_path, ec);
            std::filesystem::rename(tmp_path, out_path, ec);
        }
        if (ec) log.warn("could not publish live spectrum: " + out_path.string());
    } catch (const std::exception& e) {
        log.warn(std::string("could not write live spectrum: ") + e.what());
    }
}

static void writeScanPeaksJson(const std::string& base_dir,
                               const std::vector<SpectrumBin>& spectrum,
                               double noise_floor,
                               double trigger,
                               const std::vector<size_t>& peak_idx,
                               bool used_fallback,
                               Logger& log) {
    try {
        std::filesystem::path data_dir = std::filesystem::path(base_dir) / "data";
        std::error_code ec;
        std::filesystem::create_directories(data_dir, ec);
        const std::filesystem::path tmp_path = data_dir / "scan_peaks.json.tmp";
        const std::filesystem::path out_path = data_dir / "scan_peaks.json";
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out) {
            log.warn("could not write scan peaks: " + tmp_path.string());
            return;
        }
        std::time_t now = std::time(nullptr);
        char ts[64];
        std::tm tm{};
        gmtime_r(&now, &tm);
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S UTC", &tm);
        out << "{\n";
        out << "  \"timestamp\": \"" << ts << "\",\n";
        out << "  \"unix\": " << static_cast<long long>(now) << ",\n";
        out << "  \"noise_floor_db\": " << noise_floor << ",\n";
        out << "  \"trigger_db\": " << trigger << ",\n";
        out << "  \"fallback\": " << (used_fallback ? "true" : "false") << ",\n";
        out << "  \"peaks\": [";
        for (size_t i = 0; i < peak_idx.size(); ++i) {
            if (i) out << ",";
            const auto& b = spectrum[peak_idx[i]];
            out << "[" << (b.frequency_hz / 1000000.0) << "," << b.power_db << "]";
        }
        out << "]\n";
        out << "}\n";
        out.close();
        std::filesystem::rename(tmp_path, out_path, ec);
        if (ec) {
            std::filesystem::remove(out_path, ec);
            std::filesystem::rename(tmp_path, out_path, ec);
        }
        if (ec) log.warn("could not publish scan peaks: " + out_path.string());
    } catch (const std::exception& e) {
        log.warn(std::string("could not write scan peaks: ") + e.what());
    }
}

struct ScanCandidate {
    double frequency_hz = 0.0;
    const RadioBackend* radio = nullptr;
    double snr_db = NAN;
};

static double maxPowerNearHz(const std::vector<SpectrumBin>& spectrum, double frequency_hz, double window_hz) {
    double best = NAN;
    for (const auto& b : spectrum) {
        if (std::fabs(b.frequency_hz - frequency_hz) > window_hz) continue;
        if (!std::isfinite(best) || b.power_db > best) best = b.power_db;
    }
    return best;
}

static double scanMatchWidthHz(const Config& cfg) {
    return std::max(cfg.scan_active_skip_width_khz * 1000.0, static_cast<double>(cfg.scan_min_distance_hz));
}

struct BackendScanResult {
    std::vector<SpectrumBin> spectrum;
    double noise_floor = NAN;
    double trigger = NAN;
    std::vector<size_t> peak_idx;
    std::vector<size_t> candidate_idx;
    bool used_fallback = false;
};

static bool isNearActiveChannel(const Config& cfg, const std::vector<double>& active_mhz, double frequency_hz) {
    const double window_mhz = cfg.scan_active_skip_width_khz / 1000.0;
    for (double mhz : active_mhz) {
        if (std::fabs(mhz - frequency_hz / 1e6) <= window_mhz) return true;
    }
    return false;
}

static BackendScanResult runKa9qPowerScanForRadio(const Config& cfg, const RadioBackend& radio, Logger& log, bool allow_fallback_candidates,
                                                  const std::vector<double>& active_mhz) {
    BackendScanResult out;
    const std::string powers = "powers";
    long long start_hz = freqHz(radio.scan_min_mhz);
    long long stop_hz = freqHz(radio.scan_max_mhz);
    double center_hz = (static_cast<double>(start_hz) + static_cast<double>(stop_hz)) / 2.0;
    int bins = static_cast<int>(std::floor((static_cast<double>(stop_hz - start_hz)) / cfg.scan_power_bin_hz)) + 1;
    if (bins < 8) bins = 8;

    const std::string log_path = "/tmp/wsrx_power_" + std::to_string(::getpid()) + "_" + radio.name + ".csv";
    std::string ssrc = std::to_string(static_cast<long long>(std::llround(center_hz / 1000.0))) + "03";

    std::ostringstream cmd;
    cmd << "timeout " << (cfg.scan_spectrum_dwell_sec + 10) << " "
        << powers << " " << shellQuote(radio.ka9q_radio) << " "
        << "-f " << static_cast<long long>(std::llround(center_hz)) << " "
        << "-w " << cfg.scan_power_bin_hz << " "
        << "-b " << bins << " "
        << "-i " << cfg.scan_spectrum_dwell_sec << " "
        << "-s " << ssrc << " "
        << "-c 2 > " << shellQuote(log_path) << " 2>/tmp/wsrx_power_" << ::getpid() << "_" << radio.name << ".err";

    if (cfg.verbose || cfg.decoder_debug) log.debug("scan power command [" + radio.name + "]: " + cmd.str());

    {
        std::lock_guard<std::mutex> powers_lock(g_powers_mutex);
        int rc = std::system(cmd.str().c_str());
        if (rc != 0) {
            std::ostringstream msg;
            msg << "scan powers failed [" << radio.name << "] rc=" << rc << " - is the KA9Q 'powers' binary installed/in PATH, and is " << radio.ka9q_radio << " reachable?";
            log.warn(msg.str());
            return out;
        }
        out.spectrum = readKa9qPowerCsv(log_path, log);
        std::remove(log_path.c_str());
    }
    if (out.spectrum.empty()) {
        log.warn("scan powers produced no spectrum data [" + radio.name + "]");
        return out;
    }

    out.spectrum = mergeDuplicateFrequencyBins(out.spectrum, static_cast<double>(cfg.scan_power_bin_hz) / 2.0);
    smoothNarrowSpikes(out.spectrum, cfg.scan_power_bin_hz, kScanSmoothMaxWidthHz);

    std::vector<SpectrumBin>& spectrum = out.spectrum;
    double nf = medianPower(spectrum);
    double trigger = nf + cfg.scan_threshold_db;
    out.noise_floor = nf;
    out.trigger = trigger;
    std::ostringstream nfmsg;
    nfmsg << "scan [" << radio.name << "] noise_floor=" << nf << " dB threshold=" << cfg.scan_threshold_db << " dB trigger=" << trigger << " dB ";
    log.info(nfmsg.str());

    auto addPeakIndex = [&](std::vector<size_t>& list, size_t idx) {
        const double min_dist_hz = static_cast<double>(cfg.scan_min_distance_hz);
        for (size_t& old_idx : list) {
            if (std::fabs(spectrum[old_idx].frequency_hz - spectrum[idx].frequency_hz) <= min_dist_hz) {
                if (spectrum[idx].power_db > spectrum[old_idx].power_db) old_idx = idx;
                return;
            }
        }
        list.push_back(idx);
    };

    auto peakWidthOk = [&](size_t idx) {
        if (cfg.scan_min_peak_width_hz <= 0) return true;
        const double width_hz = estimatePeakWidthHz(spectrum, idx, trigger);
        if (width_hz >= static_cast<double>(cfg.scan_min_peak_width_hz)) return true;
        if (cfg.verbose || cfg.decoder_debug) {
            std::ostringstream msg;
            msg << "scan [" << radio.name << "] peak ignored " << (spectrum[idx].frequency_hz / 1e6)
                << " MHz width=" << width_hz << " Hz min=" << cfg.scan_min_peak_width_hz << " Hz";
            log.debug(msg.str());
        }
        return false;
    };

    std::vector<size_t> peak_idx;
    for (size_t i = 1; i + 1 < spectrum.size(); ++i) {
        if (isBlacklistedFrequencyHz(cfg, spectrum[i].frequency_hz)) continue;
        if (spectrum[i].power_db < trigger) continue;
        if (spectrum[i].power_db < spectrum[i - 1].power_db) continue;
        if (spectrum[i].power_db < spectrum[i + 1].power_db) continue;
        if (!peakWidthOk(i)) continue;
        addPeakIndex(peak_idx, i);
    }

    std::sort(peak_idx.begin(), peak_idx.end(), [&](size_t a, size_t b) {
        return spectrum[a].power_db > spectrum[b].power_db;
    });

    bool used_fallback = false;
    if (peak_idx.empty()) {
        if (!allow_fallback_candidates || cfg.scan_fallback_candidates <= 0) {
            out.peak_idx = peak_idx;
            out.used_fallback = used_fallback;
            return out;
        }
        used_fallback = true;
        std::ostringstream fbmsg;
        fbmsg << "scan [" << radio.name << "] spectrum: no peaks above threshold, checking up to "
              << cfg.scan_fallback_candidates << " strongest candidate(s) with snr >= "
              << cfg.scan_fallback_min_snr_db << " dB";
        log.info(fbmsg.str());
        std::vector<size_t> all_idx;
        all_idx.reserve(spectrum.size());
        for (size_t i = 0; i < spectrum.size(); ++i) all_idx.push_back(i);
        std::sort(all_idx.begin(), all_idx.end(), [&](size_t a, size_t b) {
            return spectrum[a].power_db > spectrum[b].power_db;
        });
        for (size_t idx : all_idx) {
            if (isBlacklistedFrequencyHz(cfg, spectrum[idx].frequency_hz)) continue;
            const double snr = spectrum[idx].power_db - nf;
            if (snr < cfg.scan_fallback_min_snr_db) break;
            if (!peakWidthOk(idx)) continue;
            addPeakIndex(peak_idx, idx);
            if (static_cast<int>(peak_idx.size()) >= cfg.scan_fallback_candidates) break;
        }
        std::sort(peak_idx.begin(), peak_idx.end(), [&](size_t a, size_t b) {
            return spectrum[a].power_db > spectrum[b].power_db;
        });
    }

    for (size_t idx : peak_idx) {
        if (static_cast<int>(out.candidate_idx.size()) >= cfg.scan_max_peaks) break;
        if (isNearActiveChannel(cfg, active_mhz, spectrum[idx].frequency_hz)) continue;
        out.candidate_idx.push_back(idx);
    }

    if (static_cast<int>(peak_idx.size()) > cfg.scan_max_peaks) peak_idx.resize(static_cast<size_t>(cfg.scan_max_peaks));

    for (size_t idx : peak_idx) {
        std::ostringstream msg;
        msg << (used_fallback ? "scan candidate " : "scan peak ") << "[" << radio.name << "] "
            << (spectrum[idx].frequency_hz / 1e6) << " MHz"
            << " level=" << spectrum[idx].power_db << " dB";
        if (cfg.scan_min_peak_width_hz > 0) msg << " width=" << estimatePeakWidthHz(spectrum, idx, trigger) << " Hz";
        if (used_fallback) msg << " snr=" << (spectrum[idx].power_db - nf) << " dB";
        log.info(msg.str());
    }

    out.peak_idx = peak_idx;
    out.used_fallback = used_fallback;
    return out;
}

static std::vector<ScanCandidate> runKa9qPowerScan(const Config& cfg, Logger& log, bool allow_fallback_candidates,
                                                   const std::vector<double>& active_mhz) {
    std::vector<SpectrumBin> merged_spectrum;
    std::vector<size_t> merged_peak_idx;
    double merged_nf = NAN;
    double merged_trigger = NAN;
    bool any_fallback = false;
    std::vector<ScanCandidate> candidates;

    const double q = static_cast<double>(cfg.scan_quantization_hz);
    std::vector<double> quantized_hz;
    auto appendUnique = [&](double hz, const RadioBackend* radio, double snr_db) {
        if (!std::isfinite(hz) || hz <= 0.0) return;
        if (isBlacklistedFrequencyHz(cfg, hz)) return;
        const double qhz = std::round(hz / q) * q;
        for (double old_qhz : quantized_hz) {
            if (std::fabs(old_qhz - qhz) < q / 2.0) return;
        }
        quantized_hz.push_back(qhz);
        candidates.push_back({hz, radio, snr_db});
    };

    std::vector<double> whitelist_snr_db(cfg.scan_whitelist_mhz.size(), NAN);

    for (const auto& radio : cfg.radios) {
        BackendScanResult res = runKa9qPowerScanForRadio(cfg, radio, log, allow_fallback_candidates, active_mhz);
        if (res.spectrum.empty()) continue;

        const size_t offset = merged_spectrum.size();
        merged_spectrum.insert(merged_spectrum.end(), res.spectrum.begin(), res.spectrum.end());
        for (size_t idx : res.peak_idx) merged_peak_idx.push_back(idx + offset);
        if (std::isfinite(res.noise_floor) && (!std::isfinite(merged_nf) || res.noise_floor < merged_nf)) merged_nf = res.noise_floor;
        if (std::isfinite(res.trigger) && (!std::isfinite(merged_trigger) || res.trigger < merged_trigger)) merged_trigger = res.trigger;
        any_fallback = any_fallback || res.used_fallback;

        for (size_t idx : res.candidate_idx) {
            appendUnique(res.spectrum[idx].frequency_hz, &radio, res.spectrum[idx].power_db - res.noise_floor);
        }

        for (size_t i = 0; i < cfg.scan_whitelist_mhz.size(); ++i) {
            const double mhz = cfg.scan_whitelist_mhz[i];
            if (!(mhz >= radio.scan_min_mhz && mhz <= radio.scan_max_mhz)) continue;
            whitelist_snr_db[i] = maxPowerNearHz(res.spectrum, mhz * 1e6, scanMatchWidthHz(cfg)) - res.noise_floor;
        }
    }

    if (!merged_spectrum.empty()) {
        writeScanSpectrumJson(g_base_dir, merged_spectrum, merged_nf, merged_trigger, merged_peak_idx, any_fallback, log);
        writeScanPeaksJson(g_base_dir, merged_spectrum, merged_nf, merged_trigger, merged_peak_idx, any_fallback, log);
    }

    for (size_t wi = 0; wi < cfg.scan_whitelist_mhz.size(); ++wi) {
        const double mhz = cfg.scan_whitelist_mhz[wi];
        if (!std::isfinite(mhz) || mhz <= 0.0) continue;
        if (isBlacklistedFrequencyMhz(cfg, mhz)) continue;
        const RadioBackend* owner = nullptr;
        for (const auto& radio : cfg.radios) {
            if (mhz >= radio.scan_min_mhz && mhz <= radio.scan_max_mhz) { owner = &radio; break; }
        }
        if (!owner) {
            if (cfg.verbose || cfg.decoder_debug) {
                log.debug("scan whitelist_mhz " + std::to_string(mhz) + " MHz falls outside every configured radio range, skipped");
            }
            continue;
        }
        if (cfg.verbose || cfg.decoder_debug) {
            log.debug("scan whitelist_mhz: forcing candidate " + std::to_string(mhz) + " MHz on [" + owner->name + "]");
        }
        appendUnique(mhz * 1e6, owner, whitelist_snr_db[wi]);
    }

    if (candidates.empty()) log.info("scan spectrum: no usable candidates");
    return candidates;
}

static std::string buildScanTypesList(const Config& cfg, Logger& log) {
    std::vector<std::string> types;
    if (cfg.decoder_type_rs41) types.push_back("RS41");
    if (cfg.decoder_type_rs92) types.push_back("RS92");
    if (cfg.decoder_type_lms6) types.push_back("LMS6");
    if (cfg.decoder_type_dfm9) types.push_back("DFM9");
    if (cfg.decoder_type_m10) types.push_back("M10");
    if (cfg.decoder_type_imet4) types.push_back("IMET4");
    if (cfg.decoder_type_imet54) types.push_back("IMET5");
    if (cfg.decoder_type_meisei) types.push_back("MEISEI");
    if (cfg.decoder_type_c34c50) types.push_back("C34C50");
    if (cfg.decoder_type_dropsonde) types.push_back("RD94RD41");
    if (cfg.decoder_type_mrz) types.push_back("MRZ");
    if (cfg.decoder_type_mts01) types.push_back("MTS01");
    if (cfg.decoder_type_cf06ht03) types.push_back("CF6GTH");
    if (cfg.decoder_type_s1) types.push_back("S1");

    if (types.empty()) {
        log.warn("config.ini [decoder]: all sonde types disabled, falling back to scanning all types");
        types = {"RS41", "DFM9", "M10", "IMET4", "IMET5", "MEISEI", "C34C50", "RD94RD41", "RS92", "LMS6", "MRZ", "MTS01", "CF6GTH", "S1"};
    }

    std::string out;
    for (size_t i = 0; i < types.size(); ++i) {
        if (i) out += ',';
        out += types[i];
    }
    return out;
}

static std::optional<ScanDetection> runSingleScanDetection(Config cfg, double frequency_mhz, Logger& log,
                                                           bool* checked = nullptr) {
    cfg.frequency_mhz = frequency_mhz;

    const int suffix = 20 + static_cast<int>(g_scan_ssrc_sequence.fetch_add(1, std::memory_order_relaxed) % 70u);
    const std::string ssrc = ka9qSsrc(frequency_mhz, suffix);
    const std::string dft_detect = joinPath(cfg.decoder_dir, "dft_detect");

    if (!fileExists(dft_detect)) {
        throw std::runtime_error("Required decoder file missing: " + dft_detect + " (decoder_dir=" + cfg.decoder_dir + ")");
    }

    if (cfg.decoder_debug) {
        std::ostringstream msg;
        msg << "scan detect trial " << frequency_mhz << " MHz";
        log.debug(msg.str());
    }

    std::string tune_cmd = buildKa9qTuneCommandFor(cfg, frequency_mhz, ssrc, cfg.scan_tune_timeout_sec);

    const int tune_rc = std::system((tune_cmd + " >/dev/null 2>&1").c_str());
    if (tune_rc != 0) {
        if (cfg.decoder_debug) {
            std::ostringstream msg;
            msg << "scan tune failed " << frequency_mhz << " MHz rc=" << tune_rc;
            log.debug(msg.str());
        }
        closeKa9qSsrc(cfg, ssrc, log);
        return std::nullopt;
    }

    std::ostringstream cmd;
    cmd << "timeout " << (cfg.scan_detect_dwell_sec * 2 + 2) << " "
        << "pcmrecord --ssrc " << ssrc
        << " --catmode --raw " << shellQuote(cfg.ka9q_pcm)
        << " | " << shellQuote(dft_detect)
        << " -t " << cfg.scan_detect_dwell_sec
        << " --types " << buildScanTypesList(cfg, log)
        << " --iq --bw 15 --dc - "
        << cfg.sample_rate << " 16 2>/dev/null";

    if (cfg.decoder_debug) {
        log.debug("scan command: " + cmd.str());
    }

    FILE* fp = popen(cmd.str().c_str(), "r");
    if (!fp) {
        closeKa9qSsrc(cfg, ssrc, log);
        return std::nullopt;
    }

    std::string output;
    char buf[1024];
    while (!g_shutdown && fgets(buf, sizeof(buf), fp)) {
        output += buf;
    }
    int rc = pclose(fp);
    closeKa9qSsrc(cfg, ssrc, log);
    if (checked != nullptr && !g_shutdown) *checked = true;

    if (cfg.decoder_debug && !output.empty()) {
        std::string one = output;
        while (!one.empty() && (one.back() == '\n' || one.back() == '\r')) one.pop_back();
        log.debug("scan dft_detect output: " + one);
    }

    auto det = parseDftDetectOutput(output, frequency_mhz);
    if (!det) {
        if (cfg.decoder_debug && rc != 0) {
            std::ostringstream msg;
            msg << "scan no sonde " << frequency_mhz << " MHz rc=" << rc;
            log.debug(msg.str());
        }
        return std::nullopt;
    }

    if (std::fabs(det->offset_hz) > 0.1) {
        det->frequency_mhz = frequency_mhz + det->offset_hz / 1000000.0;
    } else {
        det->frequency_mhz = frequency_mhz;
    }
    det->frequency_mhz = std::round(det->frequency_mhz * 1000.0) / 1000.0;
    return det;
}

static std::optional<ScanDetection> runSingleScanDetectionRefined(const Config& cfg, double frequency_mhz, Logger& log,
                                                                  bool* checked = nullptr) {
    auto det = runSingleScanDetection(cfg, frequency_mhz, log, checked);
    if (!det) return std::nullopt;

    double current_mhz = frequency_mhz;
    for (int iter = 0; iter < 2 && !g_shutdown; ++iter) {
        if (std::fabs(det->frequency_mhz - current_mhz) < 0.0005) break;
        current_mhz = det->frequency_mhz;
        auto refined = runSingleScanDetection(cfg, current_mhz, log);
        if (!refined) break;
        if (cfg.verbose) {
            std::ostringstream msg;
            msg << "scan refine " << refined->sonde_type << " re-centered at " << current_mhz
                << " MHz -> " << refined->frequency_mhz << " MHz score=" << refined->score;
        }
        det = refined;
    }
    return det;
}

static void addUniqueOffset(std::vector<double>& offsets, double value) {
    for (double old : offsets) {
        if (std::fabs(old - value) < 0.1) return;
    }
    offsets.push_back(value);
}

static std::vector<double> buildOffsetTrialsHz(const Config& cfg) {
    std::vector<double> offsets;

    addUniqueOffset(offsets, 0.0);

    if (std::fabs(cfg.scan_decoder_offset_hz) > 0.1) {
        addUniqueOffset(offsets, cfg.scan_decoder_offset_hz);
    }

    return offsets;
}

static std::optional<ScanDetection> runScanDetection(const Config& cfg, double peak_mhz, Logger& log,
                                                     bool* checked = nullptr) {
    auto offsets = buildOffsetTrialsHz(cfg);
    std::optional<ScanDetection> best;
    double best_score = -1.0;

    if (cfg.verbose) {
        std::ostringstream msg;
        msg << "scan detect around " << peak_mhz << " MHz offsets=";
        for (size_t i = 0; i < offsets.size(); ++i) {
            if (i) msg << ",";
            msg << offsets[i];
        }
        msg << " Hz";
        log.debug(msg.str());
    }

    for (double off_hz : offsets) {
        if (g_shutdown) break;
        const double trial_mhz = peak_mhz + off_hz / 1000000.0;
        auto det = runSingleScanDetectionRefined(cfg, trial_mhz, log, checked);
        if (!det) continue;

        double score = std::isnan(det->score) ? 0.0 : std::fabs(det->score);
        double candidate_offset_hz = (det->frequency_mhz - peak_mhz) * 1000000.0;
        double current_offset_hz = best ? best->offset_hz : 1e99;
        const double score_margin = 0.01;
        bool take = false;
        if (!best) {
            take = true;
        } else if (score > best_score + score_margin) {
            take = true;
        } else if (std::fabs(score - best_score) <= score_margin) {
            take = std::fabs(candidate_offset_hz) < std::fabs(current_offset_hz);
        }
        if (take) {
            best = det;
            best_score = score;
            best->offset_hz = candidate_offset_hz;
        }
    }

    if (best && cfg.verbose) {
        std::ostringstream msg;
        msg << "scan best " << best->sonde_type << " near " << peak_mhz
            << " MHz offset=" << best->offset_hz << " Hz score=" << best->score
            << " -> " << best->frequency_mhz << " MHz";
        log.debug(msg.str());
    }

    return best;
}

struct Channel {
    Config cfg;
    DecoderProcess decoder;
    TelemetryParser parser;
    bool got_frame = false;
    double scan_snr_db = NAN;
    bool fixed = false;
    bool receiving = false;
    std::chrono::steady_clock::time_point started;
    std::chrono::steady_clock::time_point last_frame;
    std::atomic<bool> stop_requested{false};
    std::atomic<bool> reader_exited{false};
    std::thread reader_thread;
    std::mutex state_mutex;
};

static bool frequencyAlreadyActiveLocked(const std::vector<std::unique_ptr<Channel>>& channels, double mhz, double window_khz) {
    const double window_mhz = window_khz / 1000.0;
    for (const auto& ch : channels) {
        if (std::fabs(ch->cfg.frequency_mhz - mhz) <= window_mhz) return true;
    }
    return false;
}

static void writeChannelsJson(const std::vector<std::unique_ptr<Channel>>& channels, Logger& log) {
    const std::filesystem::path data_dir = std::filesystem::path(g_base_dir) / "data";
    const std::filesystem::path tmp_path = data_dir / "channels.json.tmp";
    const std::filesystem::path out_path = data_dir / "channels.json";
    std::error_code ec;
    std::filesystem::create_directories(data_dir, ec);

    std::ostringstream js;
    js << "{\"pid\":" << ::getpid() << ",\"updated\":" << static_cast<long long>(std::time(nullptr)) << ",\"channels\":[";
    for (size_t i = 0; i < channels.size(); ++i) {
        std::ostringstream freq;
        freq << channels[i]->cfg.frequency_mhz;
        if (i) js << ",";
        js << "{\"frequency\":\"" << freq.str() << "\",\"decoder\":\"" << decoderLabel(channels[i]->cfg.decoder) << "\"";
        if (channels[i]->fixed) js << ",\"fixed\":true";
        if (channels[i]->receiving) js << ",\"receiving\":true";
        js << "}";
    }
    js << "]}\n";

    {
        std::ofstream out(tmp_path, std::ios::trunc);
        if (!out) {
            log.warn("could not write channel list: " + tmp_path.string());
            return;
        }
        out << js.str();
    }
    std::filesystem::rename(tmp_path, out_path, ec);
    if (ec) log.warn("could not publish channel list: " + out_path.string() + ": " + ec.message());
}

static std::unique_ptr<Channel> startChannelProcess(Config cfg, Logger& log) {
    if (normalizeDecoderName(cfg.decoder) == "rs92") {
        const std::string ephemeris_path = Rs92Ephemeris::ensure(cfg, log);
        if (ephemeris_path.empty()) {
            throw std::runtime_error(
                "Could not obtain an RS92 ephemeris file (download failed and no cached file available)");
        }
        cfg.rs92_ephemeris_file = ephemeris_path;
    }

    auto ch = std::make_unique<Channel>();
    ch->cfg = cfg;
    ch->started = std::chrono::steady_clock::now();
    ch->last_frame = ch->started;

    std::string command = buildDecoderCommand(ch->cfg);
    std::ostringstream msg;
    msg << "starting decoder channel " << ch->cfg.frequency_mhz << " MHz: ";
    log.info(msg.str());

    if (!ch->decoder.start(command)) {
        throw std::runtime_error("Could not start decoder process");
    }
    return ch;
}

static void channelReaderThread(Channel* ch, const Config& base_cfg, Logger& log, Uploader& uploader, UdpSender& udp_sender) {
    constexpr int kReadWaitMs = 250;
    while (!g_shutdown && !ch->stop_requested.load()) {
        auto line = ch->decoder.readLine(kReadWaitMs);
        if (!line) {
            if (!ch->decoder.isRunning()) break;
            if (ch->decoder.atEof()) std::this_thread::sleep_for(std::chrono::milliseconds(kReadWaitMs));
            continue;
        }

        if (base_cfg.verbose && shouldLogDecoderLine(*line, base_cfg.decoder_debug)) {
            std::ostringstream prefix;
            prefix << "decoder " << ch->cfg.frequency_mhz << ": " << *line;
            log.debug(prefix.str());
        }
        auto frame = ch->parser.parseLine(*line, ch->cfg.frequency_mhz);
        if (!frame) continue;
        fillMissingVelocity(*frame);

        bool first_frame = false;
        {
            std::lock_guard<std::mutex> lock(ch->state_mutex);
            first_frame = !ch->got_frame;
            ch->got_frame = true;
            ch->last_frame = std::chrono::steady_clock::now();
        }
        if (first_frame) g_scan_backoff.recordHit(ch->cfg.frequency_mhz * 1e6);

        appendDecoderJsonLog(*frame);
        uploader.sendTelemetry(*frame);
        udp_sender.sendTelemetry(*frame);
    }

    ch->reader_exited.store(true);
}

static std::unique_ptr<Channel> startChannelWithReader(Config cfg, const Config& base_cfg, Logger& log, Uploader& uploader, UdpSender& udp_sender) {
    auto ch = startChannelProcess(cfg, log);
    Channel* ptr = ch.get();
    ptr->reader_thread = std::thread(channelReaderThread, ptr, std::cref(base_cfg), std::ref(log), std::ref(uploader), std::ref(udp_sender));
    return ch;
}

static void stopChannel(Channel& ch, Logger& log) {
    std::ostringstream msg;
    msg << "stopping decoder channel " << ch.cfg.frequency_mhz << " MHz";
    log.info(msg.str());
    ch.stop_requested.store(true);
    ch.decoder.stop();
    if (ch.reader_thread.joinable()) ch.reader_thread.join();
    closeKa9qChannel(ch.cfg, log);
}

static size_t scanChannelCountLocked(const std::vector<std::unique_ptr<Channel>>& channels) {
    size_t n = 0;
    for (const auto& ch : channels) if (!ch->fixed) ++n;
    return n;
}

static bool isSupportedDecoderName(const std::string& d) {
    return d == "rs41" || d == "rs92" || d == "lms6" || d == "dfm" || d == "m10" || d == "m20" ||
           d == "imet" || d == "imet54" || d == "meisei" || d == "s1" || d == "dropsonde" ||
           d == "mrz" || d == "mts01" || d == "cf06ht03" || d == "c34c50";
}

static void applyDecoderChannelSettings(Config& chcfg, const std::string& decoder_name) {
    if (decoder_name == "s1") {
        chcfg.sample_rate = 96000;
        chcfg.ka9q_low_hz = -45000;
        chcfg.ka9q_high_hz = 45000;
    }
    if (decoder_name == "rs41" || decoder_name == "dfm") {
        chcfg.ka9q_low_hz = -3000;
        chcfg.ka9q_high_hz = 3000;
    }
    if (decoder_name == "m10" || decoder_name == "m20") {
        chcfg.ka9q_low_hz = -12000;
        chcfg.ka9q_high_hz = 12000;
    }
}

static const RadioBackend* radioForFrequency(const Config& cfg, double mhz) {
    for (const auto& radio : cfg.radios) {
        if (mhz >= radio.scan_min_mhz && mhz <= radio.scan_max_mhz) return &radio;
    }
    return nullptr;
}

struct FixedChannelSpec {
    double mhz = 0.0;
    std::string decoder;
};

static std::string fixedDecoderAlias(std::string t) {
    t = lowerCopy(t);
    if (t == "ims100" || t == "ims" || t == "imsmeisei" || t == "rs11g") return "meisei";
    if (t == "windsond" || t == "s1") return "s1";
    if (t == "c50" || t == "c34" || t == "srsc50" || t == "srs-c50") return "c34c50";
    if (t == "imet4" || t == "imet1") return "imet";
    if (t == "imet50") return "imet54";
    if (t == "mp3" || t == "mp3h1") return "mrz";
    if (t == "rd41" || t == "rd94") return "dropsonde";
    return normalizeDecoderName(t);
}

static std::vector<FixedChannelSpec> loadFixedChannels(const std::string& path, Logger& log) {
    std::vector<FixedChannelSpec> out;
    std::ifstream in(path);
    if (!in) return out;
    std::string line;
    while (std::getline(in, line)) {
        const auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        for (char& c : line) if (c == ',' || c == ';' || c == '\t') c = ' ';
        std::istringstream iss(line);
        std::string f_tok, d_tok;
        if (!(iss >> f_tok)) continue;
        if (!(iss >> d_tok)) continue;
        double mhz = 0.0;
        try { mhz = std::stod(f_tok); } catch (...) { continue; }
        if (!std::isfinite(mhz) || mhz <= 0.0) continue;
        const std::string d = fixedDecoderAlias(d_tok);
        if (!isSupportedDecoderName(d)) {
            log.warn("whitelist: unknown decoder type '" + d_tok + "' for " + f_tok + " MHz, line ignored");
            continue;
        }
        out.push_back(FixedChannelSpec{mhz, d});
    }
    return out;
}

static void scanForChannelsThreaded(const Config& cfg, Logger& log, std::vector<std::unique_ptr<Channel>>& channels,
                                    std::mutex& channels_mutex, Uploader& uploader, UdpSender& udp_sender) {
    size_t active_count = 0;
    std::vector<double> active_mhz;
    {
        std::lock_guard<std::mutex> lock(channels_mutex);
        active_count = scanChannelCountLocked(channels);
        for (const auto& ch : channels) active_mhz.push_back(ch->cfg.frequency_mhz);
    }
    if (static_cast<int>(active_count) >= cfg.scan_max_channels) return;

    const bool allow_fallback_candidates = (active_count == 0) || cfg.scan_fallback_when_active;
    std::vector<ScanCandidate> peaks = runKa9qPowerScan(cfg, log, allow_fallback_candidates, active_mhz);
    if (peaks.empty()) return;

    struct Candidate {
        double f_mhz;
        const RadioBackend* radio;
        double snr_db;
    };
    std::vector<Candidate> candidates;
    candidates.reserve(peaks.size());
    int held_back = 0;
    for (const auto& peak : peaks) {
        const double f_mhz = peak.frequency_hz / 1e6;
        if (isBlacklistedFrequencyMhz(cfg, f_mhz)) {
            std::ostringstream msg;
            msg << "scan skip never-scan peak " << f_mhz << " MHz";
            log.debug(msg.str());
            continue;
        }
        int remaining_sec = 0;
        if (g_scan_backoff.holdBack(peak.frequency_hz, peak.snr_db, &remaining_sec)) {
            ++held_back;
            if (cfg.verbose) {
                std::ostringstream msg;
                msg << "scan hold back " << f_mhz << " MHz: checked recently without result, next check in "
                    << remaining_sec << " s";
            }
            continue;
        }
        candidates.push_back({f_mhz, peak.radio, peak.snr_db});
    }
    if (held_back > 0) {
        std::ostringstream msg;
        msg << "scan: " << held_back << " candidate(s) held back (checked recently without result)";
    }
    if (candidates.empty()) return;

    const int max_parallel = std::max(1, cfg.scan_parallel_detections);

    struct TrialResult {
        std::optional<ScanDetection> det;
        bool checked = false;
    };
    struct Trial {
        double f_mhz;
        const RadioBackend* radio;
        double snr_db;
        std::future<TrialResult> fut;
    };

    auto noteMiss = [&](double f_mhz, double snr_db, const char* reason) {
        const int hold = g_scan_backoff.recordMiss(f_mhz * 1e6, snr_db);
        if (hold <= 0) return;
        std::ostringstream msg;
        msg << "scan " << reason << " at " << f_mhz << " MHz, next check in " << hold << " s"
            << " (sooner if the level rises by " << cfg.scan_recheck_rise_db << " dB)";
    };
    std::vector<Trial> inflight;
    size_t next_idx = 0;
    int detections = 0;

    auto tryLaunchMore = [&]() {
        while (next_idx < candidates.size() && inflight.size() < static_cast<size_t>(max_parallel)) {
            const double f_mhz = candidates[next_idx].f_mhz;
            const RadioBackend* radio = candidates[next_idx].radio;
            const double snr_db = candidates[next_idx].snr_db;
            ++next_idx;
            {
                std::lock_guard<std::mutex> lock(channels_mutex);
                if (static_cast<int>(scanChannelCountLocked(channels)) >= cfg.scan_max_channels) return;
                if (frequencyAlreadyActiveLocked(channels, f_mhz, cfg.scan_active_skip_width_khz)) {
                    std::ostringstream msg;
                    msg << "scan skip active peak " << f_mhz << " MHz";
                    log.debug(msg.str());
                    continue;
                }
            }

            Config scan_cfg = cfg;
            if (radio != nullptr) {
                scan_cfg.ka9q_radio = radio->ka9q_radio;
                scan_cfg.ka9q_pcm = radio->ka9q_pcm;
            }
            inflight.push_back(Trial{
                f_mhz,
                radio,
                snr_db,
                std::async(std::launch::async, [scan_cfg, f_mhz, &log]() {
                    TrialResult r;
                    r.det = runScanDetection(scan_cfg, f_mhz, log, &r.checked);
                    return r;
                })
            });
        }
    };

    tryLaunchMore();

    while (!inflight.empty()) {
        if (g_shutdown) break;

        bool progressed = false;
        for (size_t i = 0; i < inflight.size(); ++i) {
            if (inflight[i].fut.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready) continue;

            const double f_mhz = inflight[i].f_mhz;
            const RadioBackend* radio = inflight[i].radio;
            const double snr_db = inflight[i].snr_db;
            TrialResult result = inflight[i].fut.get();
            const std::optional<ScanDetection>& det = result.det;
            inflight.erase(inflight.begin() + static_cast<long>(i));
            progressed = true;

            if (!det && result.checked) noteMiss(f_mhz, snr_db, "no sonde");

            if (det) {
                ++detections;
                const std::string decoder_name = normalizeDecoderName(det->sonde_type);
                if (!isSupportedDecoderName(decoder_name)) {
                    std::ostringstream unsupported;
                    unsupported << "scan detected unsupported sonde " << det->sonde_type
                                << " near " << f_mhz << " MHz";
                    log.warn(unsupported.str());
                    noteMiss(f_mhz, snr_db, "unsupported sonde");
                } else {
                    const double start_freq = det->frequency_mhz;
                    std::lock_guard<std::mutex> lock(channels_mutex);
                    if (static_cast<int>(scanChannelCountLocked(channels)) < cfg.scan_max_channels &&
                        !frequencyAlreadyActiveLocked(channels, start_freq, cfg.scan_active_skip_width_khz)) {
                        Config chcfg = cfg;
                        chcfg.frequency_mhz = start_freq;
                        chcfg.decoder = decoder_name;
                        if (radio != nullptr) {
                            chcfg.ka9q_radio = radio->ka9q_radio;
                            chcfg.ka9q_pcm = radio->ka9q_pcm;
                        }

                        applyDecoderChannelSettings(chcfg, decoder_name);

                        std::ostringstream hit;
                        hit << "scan detected " << det->sonde_type << " at " << f_mhz << " MHz";
                        if (radio != nullptr) hit << " via [" << radio->name << "]";
                        if (std::fabs(det->offset_hz) > 0.1) {
                            hit << " offset=" << det->offset_hz << " Hz -> " << start_freq << " MHz";
                        }
                        if (!std::isnan(det->score)) hit << " score=" << det->score;
                        log.info(hit.str());

                        try {
                            auto ch = startChannelWithReader(chcfg, cfg, log, uploader, udp_sender);
                            ch->scan_snr_db = snr_db;
                            channels.push_back(std::move(ch));
                            writeChannelsJson(channels, log);
                        } catch (const std::exception& e) {
                            log.warn(std::string("could not start decoder channel: ") + e.what());
                            noteMiss(start_freq, snr_db, "decoder start failed");
                        }
                    }
                }
            }

            tryLaunchMore();
            break;
        }

        if (!progressed) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (detections == 0) {
        log.info("scan finished: no radiosonde signatures detected on peaks");
    }
}

static void updateLiveSpectrumOnce(const Config& cfg, Logger& log) {
    const std::string powers = "powers";
    std::vector<SpectrumBin> merged_spectrum;

    for (const auto& radio : cfg.radios) {
        long long start_hz = freqHz(radio.scan_min_mhz);
        long long stop_hz = freqHz(radio.scan_max_mhz);
        double center_hz = (static_cast<double>(start_hz) + static_cast<double>(stop_hz)) / 2.0;
        int bins = static_cast<int>(std::floor((static_cast<double>(stop_hz - start_hz)) / cfg.scan_power_bin_hz)) + 1;
        if (bins < 8) bins = 8;

        const std::string log_path = "/tmp/wsrx_live_power_" + std::to_string(::getpid()) + "_" + radio.name + ".csv";
        std::string ssrc = std::to_string(static_cast<long long>(std::llround(center_hz / 1000.0))) + "13";

        std::ostringstream cmd;
        cmd << "timeout " << (cfg.live_spectrum_dwell_sec + 10) << " "
            << powers << " " << shellQuote(radio.ka9q_radio) << " "
            << "-f " << static_cast<long long>(std::llround(center_hz)) << " "
            << "-w " << cfg.scan_power_bin_hz << " "
            << "-b " << bins << " "
            << "-i " << cfg.live_spectrum_dwell_sec << " "
            << "-s " << ssrc << " "
            << "-c 2 > " << shellQuote(log_path) << " 2>/tmp/wsrx_live_power_" << ::getpid() << "_" << radio.name << ".err";

        std::vector<SpectrumBin> spectrum;
        {
            std::lock_guard<std::mutex> powers_lock(g_powers_mutex);
            int rc = std::system(cmd.str().c_str());
            if (rc != 0) {
                if (cfg.verbose) {
                    std::ostringstream msg;
                    msg << "live spectrum powers failed [" << radio.name << "] rc=" << rc;
                    log.debug(msg.str());
                }
                continue;
            }
            spectrum = readKa9qPowerCsv(log_path, log);
            std::remove(log_path.c_str());
        }
        merged_spectrum.insert(merged_spectrum.end(), spectrum.begin(), spectrum.end());
    }

    if (merged_spectrum.empty()) return;
    double nf = medianPower(merged_spectrum);
    double trigger = nf + cfg.scan_threshold_db;
    writeLiveSpectrumJson(g_base_dir, merged_spectrum, nf, trigger, log);
}

static constexpr auto kLiveSpectrumRequestTimeout = std::chrono::seconds(20);

static bool liveSpectrumWanted() {
    const std::filesystem::path marker = std::filesystem::path(g_base_dir) / "data" / "live_spectrum.request";
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(marker, ec);
    if (ec) return false;
    return std::filesystem::file_time_type::clock::now() - mtime < kLiveSpectrumRequestTimeout;
}

static void spectrumWorkerThread(const Config& cfg, Logger& log) {
    auto last = std::chrono::steady_clock::now() - std::chrono::seconds(cfg.live_spectrum_interval_sec + 1);
    while (!g_shutdown) {
        auto now = std::chrono::steady_clock::now();
        auto since = std::chrono::duration_cast<std::chrono::seconds>(now - last).count();
        if (since >= cfg.live_spectrum_interval_sec && liveSpectrumWanted()) {
            last = now;
            updateLiveSpectrumOnce(cfg, log);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    log.info("live spectrum thread stopped");
}

static void scanWorkerThread(const Config& cfg, Logger& log, std::vector<std::unique_ptr<Channel>>& channels,
                             std::mutex& channels_mutex, Uploader& uploader, UdpSender& udp_sender) {
    auto last_scan = std::chrono::steady_clock::now() - std::chrono::seconds(cfg.scan_interval_sec + 1);
    while (!g_shutdown) {
        auto now = std::chrono::steady_clock::now();
        auto since_scan = std::chrono::duration_cast<std::chrono::seconds>(now - last_scan).count();
        size_t active_count = 0;
        {
            std::lock_guard<std::mutex> lock(channels_mutex);
            active_count = scanChannelCountLocked(channels);
        }
        if (since_scan >= cfg.scan_interval_sec && static_cast<int>(active_count) < cfg.scan_max_channels) {
            scanForChannelsThreaded(cfg, log, channels, channels_mutex, uploader, udp_sender);
            last_scan = std::chrono::steady_clock::now();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    log.info("scan thread stopped");
}

struct FixedChannelWatch {
    std::string path;
    std::filesystem::file_time_type mtime{};
    bool loaded = false;
    std::vector<FixedChannelSpec> specs;
    std::chrono::steady_clock::time_point last_check{};
    std::vector<std::pair<double, std::chrono::steady_clock::time_point>> retry_after;
};

static constexpr auto kFixedCheckInterval = std::chrono::seconds(3);
static constexpr auto kFixedRestartDelay = std::chrono::seconds(10);

static void maintainFixedChannelsLocked(FixedChannelWatch& w, const Config& cfg, Logger& log,
                                        std::vector<std::unique_ptr<Channel>>& channels,
                                        Uploader& uploader, UdpSender& udp_sender, bool& channels_changed) {
    if (w.path.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    if (w.loaded && now - w.last_check < kFixedCheckInterval) return;
    w.last_check = now;

    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(w.path, ec);
    if (!ec && (!w.loaded || mtime != w.mtime)) {
        w.mtime = mtime;
        w.specs = loadFixedChannels(w.path, log);
        w.loaded = true;
        std::ostringstream msg;
        msg << "whitelist: " << w.specs.size() << " fixed channel(s)";
        for (const auto& sp : w.specs) msg << " " << sp.mhz << "/" << decoderLabel(sp.decoder);
        log.info(msg.str());
    } else if (ec && !w.loaded) {
        w.loaded = true;
    }

    const double window_mhz = cfg.scan_active_skip_width_khz / 1000.0;

    for (auto& ch : channels) {
        if (!ch->fixed) continue;
        bool wanted = false;
        for (const auto& sp : w.specs) {
            if (std::fabs(ch->cfg.frequency_mhz - sp.mhz) <= window_mhz && normalizeDecoderName(ch->cfg.decoder) == sp.decoder) {
                wanted = true;
                break;
            }
        }
        if (!wanted) {
            ch->fixed = false;
            std::lock_guard<std::mutex> state_lock(ch->state_mutex);
            ch->started = now;
            ch->last_frame = now;
            channels_changed = true;
        }
    }

    for (const auto& sp : w.specs) {
        bool running = false;
        for (auto it = channels.begin(); it != channels.end();) {
            Channel& ch = **it;
            if (std::fabs(ch.cfg.frequency_mhz - sp.mhz) <= window_mhz) {
                if (normalizeDecoderName(ch.cfg.decoder) == sp.decoder) {
                    if (!ch.fixed) { ch.fixed = true; channels_changed = true; }
                    running = true;
                    ++it;
                    continue;
                }
                stopChannel(ch, log);
                it = channels.erase(it);
                channels_changed = true;
                continue;
            }
            ++it;
        }
        if (running) continue;

        bool wait = false;
        for (const auto& ra : w.retry_after) {
            if (std::fabs(ra.first - sp.mhz) < 1e-6 && now < ra.second) { wait = true; break; }
        }
        if (wait) continue;

        Config chcfg = cfg;
        chcfg.frequency_mhz = sp.mhz;
        chcfg.decoder = sp.decoder;
        if (const RadioBackend* radio = radioForFrequency(cfg, sp.mhz)) {
            chcfg.ka9q_radio = radio->ka9q_radio;
            chcfg.ka9q_pcm = radio->ka9q_pcm;
        } else if (!cfg.radios.empty()) {
            std::ostringstream msg;
            msg << "whitelist: fixed channel " << sp.mhz << " MHz is outside every configured radio range, using the first radio";
            log.warn(msg.str());
        }
        applyDecoderChannelSettings(chcfg, sp.decoder);

        {
            std::ostringstream msg;
            msg << "whitelist: starting fixed channel " << sp.mhz << " MHz " << decoderLabel(sp.decoder);
            log.info(msg.str());
        }
        w.retry_after.erase(std::remove_if(w.retry_after.begin(), w.retry_after.end(),
                                           [&](const auto& ra) { return std::fabs(ra.first - sp.mhz) < 1e-6; }),
                            w.retry_after.end());
        w.retry_after.emplace_back(sp.mhz, now + kFixedRestartDelay);
        try {
            auto ch = startChannelWithReader(chcfg, cfg, log, uploader, udp_sender);
            ch->fixed = true;
            channels.push_back(std::move(ch));
            channels_changed = true;
        } catch (const std::exception& e) {
            log.warn(std::string("whitelist: could not start fixed channel: ") + e.what());
        }
    }
}

static std::vector<double> readFrequencyFile(const std::string& path) {
    std::vector<double> out;
    std::ifstream in(path);
    if (!in) throw std::runtime_error("could not open " + path);
    std::string line;
    while (std::getline(in, line)) {
        const auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        for (char& c : line) if (c == ',' || c == ';') c = ' ';
        std::istringstream iss(line);
        std::string tok;
        while (iss >> tok) {
            try {
                const double mhz = std::stod(tok);
                if (std::isfinite(mhz) && mhz > 0.0) out.push_back(mhz);
            } catch (...) {
            }
        }
    }
    return out;
}

static std::vector<double> mergeFrequencies(std::vector<double> base, const std::vector<double>& extra) {
    for (double mhz : extra) {
        bool present = false;
        for (double b : base) if (std::fabs(b - mhz) < 1e-6) { present = true; break; }
        if (!present) base.push_back(mhz);
    }
    return base;
}

struct BlacklistWatch {
    std::string path;
    std::vector<double> base_mhz;
    std::filesystem::file_time_type mtime{};
    bool have_mtime = false;
    std::chrono::steady_clock::time_point last_check{};
};

static void initBlacklist(BlacklistWatch& w, const Config& cfg) {
    w.path = resolveRelativeToBaseDir(cfg.scan_blacklist_file);
    std::vector<double> from_file;
    if (!w.path.empty()) {
        try { from_file = readFrequencyFile(w.path); } catch (...) {}
        std::error_code ec;
        w.mtime = std::filesystem::last_write_time(w.path, ec);
        w.have_mtime = !ec;
    }
    for (double mhz : cfg.scan_blacklist_mhz) {
        bool in_file = false;
        for (double f : from_file) if (std::fabs(f - mhz) < 1e-6) { in_file = true; break; }
        if (!in_file) w.base_mhz.push_back(mhz);
    }
    std::lock_guard<std::mutex> lock(g_blacklist_mutex);
    g_blacklist_mhz = cfg.scan_blacklist_mhz;
}

static void reloadBlacklistIfChanged(BlacklistWatch& w, Logger& log) {
    if (w.path.empty()) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - w.last_check < std::chrono::seconds(3)) return;
    w.last_check = now;
    std::error_code ec;
    const auto mtime = std::filesystem::last_write_time(w.path, ec);
    if (ec) return;
    if (w.have_mtime && mtime == w.mtime) return;
    w.mtime = mtime;
    w.have_mtime = true;
    std::vector<double> list;
    try {
        list = mergeFrequencies(w.base_mhz, readFrequencyFile(w.path));
    } catch (const std::exception& e) {
        log.warn(std::string("blacklist: could not read: ") + e.what());
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_blacklist_mutex);
        g_blacklist_mhz = list;
    }
    std::ostringstream msg;
    msg << "blacklist reloaded: " << list.size() << " frequenc" << (list.size() == 1 ? "y" : "ies");
    log.info(msg.str());
}

int main(int argc, char** argv) {
    try {
        Args args = Args::parse(argc, argv);
        if (args.has("help")) {
            Args::printHelp(argv[0]);
            return 0;
        }

        g_base_dir = executableDir(argv[0]);
        const std::string config_path = joinPath(g_base_dir, "config.ini");
        StationWatch station_watch;
        readConfigStamp(config_path, station_watch.applied);
        Config cfg = Config::load(args, config_path);
        station_watch.current = StationLocation{cfg.station_lat, cfg.station_lon, cfg.station_alt};
        applyRuntimeDefaults(cfg);
        validateRequiredDecoderFiles(cfg);
        Logger log(cfg.verbose);
        Uploader uploader(cfg, log);
        UdpSender udp_sender(cfg, log);

        std::signal(SIGINT, handleSignal);
        std::signal(SIGTERM, handleSignal);

        log.info(std::string("wsrx ") + WSRX_VERSION + " started");
        log.info(std::string("programmed by Jean-Michael Grobel (DO2JMG)"));
        writeVersionJson(g_base_dir, log);
        {
            std::ostringstream msg;
            msg << "auto scan enabled range=" << cfg.scan_min_mhz << "-" << cfg.scan_max_mhz
                << " MHz max_channels=" << cfg.scan_max_channels
                << " radios=" << cfg.radios.size();
            log.info(msg.str());
        }
        for (const auto& radio : cfg.radios) {
            std::ostringstream msg;
            msg << "radio [" << radio.name << "] " << radio.scan_min_mhz << "-" << radio.scan_max_mhz
                << " MHz via " << radio.ka9q_radio << " / " << radio.ka9q_pcm;
            log.info(msg.str());
        }

        if (cfg.decoder_type_rs92 && cfg.rs92_ephemeris_file.empty()) {
            log.info("RS92 ephemeris: running startup test download...");
            const std::string test_path = Rs92Ephemeris::ensure(cfg, log);
            if (test_path.empty()) {
                log.warn(
                    "RS92 ephemeris: startup test download failed and no cached file is available. "
                    "RS92 decoding will not work until this succeeds (checked again on next RS92 detection). "
                    "Check internet connectivity / firewall for gssc.esa.int and igs.bkg.bund.de.");
            } else {
                log.info("RS92 ephemeris: startup test OK, using " + test_path);
            }
        }

        uploader.maybeSendReceiverPosition();

        {
            ScanBackoff::Settings backoff;
            backoff.min_sec = cfg.scan_recheck_min_sec;
            backoff.max_sec = cfg.scan_recheck_max_sec;
            backoff.rise_db = cfg.scan_recheck_rise_db;
            backoff.match_hz = scanMatchWidthHz(cfg);
            g_scan_backoff.configure(backoff);
            std::ostringstream msg;
            if (g_scan_backoff.enabled()) {
                msg << "scan re-check back-off " << cfg.scan_recheck_min_sec << ".." << cfg.scan_recheck_max_sec
                    << " s, early re-check on +" << cfg.scan_recheck_rise_db << " dB";
            } else {
                msg << "scan re-check back-off disabled (recheck_min_sec = 0)";
            }
        }

        std::vector<std::unique_ptr<Channel>> channels;
        std::mutex channels_mutex;
        FixedChannelWatch fixed_watch;
        fixed_watch.path = resolveRelativeToBaseDir(cfg.scan_whitelist_file);
        BlacklistWatch blacklist_watch;
        initBlacklist(blacklist_watch, cfg);
        std::thread scan_thread;
        std::thread spectrum_thread;

        writeChannelsJson(channels, log);

        spectrum_thread = std::thread(spectrumWorkerThread, std::cref(cfg), std::ref(log));
        scan_thread = std::thread(scanWorkerThread, std::cref(cfg), std::ref(log), std::ref(channels),
                                  std::ref(channels_mutex), std::ref(uploader), std::ref(udp_sender));

        cleanupOldSondeLogs(log);
        cleanupOldTempFiles(log);
        truncateLogsIfDue(log);
        auto last_log_cleanup = std::chrono::steady_clock::now();

        while (!g_shutdown) {
            followStationPosition(station_watch, args, config_path, uploader, udp_sender, log);
            reloadBlacklistIfChanged(blacklist_watch, log);
            uploader.maybeSendReceiverPosition();

            if (std::chrono::steady_clock::now() - last_log_cleanup >= kSondeLogCleanupInterval) {
                last_log_cleanup = std::chrono::steady_clock::now();
                cleanupOldSondeLogs(log);
                cleanupOldTempFiles(log);
                truncateLogsIfDue(log);
            }

            {
                std::lock_guard<std::mutex> lock(channels_mutex);
                bool channels_changed = false;
                for (auto it = channels.begin(); it != channels.end();) {
                    Channel& ch = **it;
                    bool remove = false;
                    bool got_frame = false;
                    std::chrono::steady_clock::time_point started;
                    std::chrono::steady_clock::time_point last_frame;
                    {
                        std::lock_guard<std::mutex> state_lock(ch.state_mutex);
                        got_frame = ch.got_frame;
                        started = ch.started;
                        last_frame = ch.last_frame;
                    }

                    {
                        const auto age_now = std::chrono::steady_clock::now() - last_frame;
                        const bool receiving_now = got_frame && age_now <= std::chrono::seconds(30);
                        if (receiving_now != ch.receiving) {
                            ch.receiving = receiving_now;
                            channels_changed = true;
                        }
                    }

                    if (ch.reader_exited.load()) {
                        log.warn(ch.fixed ? "decoder reader stopped (fixed channel, restarting)" : "decoder reader stopped");
                        remove = true;
                    } else if (ch.fixed) {
                    } else {
                        auto now = std::chrono::steady_clock::now();
                        auto age = std::chrono::duration_cast<std::chrono::seconds>(now - last_frame).count();
                        auto noframe_age = std::chrono::duration_cast<std::chrono::seconds>(now - started).count();
                        if (got_frame && age > cfg.channel_timeout_sec) {
                            std::ostringstream msg;
                            msg << "channel timeout " << ch.cfg.frequency_mhz << " MHz: no frame for " << age << "s";
                            log.warn(msg.str());
                            remove = true;
                        } else if (!got_frame && noframe_age > cfg.channel_timeout_sec) {
                            std::ostringstream msg;
                            msg << "channel timeout " << ch.cfg.frequency_mhz << " MHz: no valid frame after " << noframe_age << "s";
                            log.warn(msg.str());
                            remove = true;
                        }
                    }

                    if (remove) {
                        if (!got_frame && !ch.fixed) {
                            const int hold = g_scan_backoff.recordMiss(ch.cfg.frequency_mhz * 1e6, ch.scan_snr_db);
                            if (hold > 0) {
                                std::ostringstream msg;
                                msg << "scan: " << ch.cfg.frequency_mhz << " MHz gave no valid frame, next check in "
                                    << hold << " s";
                            }
                        }
                        stopChannel(ch, log);
                        it = channels.erase(it);
                        channels_changed = true;
                    } else {
                        ++it;
                    }
                }
                maintainFixedChannelsLocked(fixed_watch, cfg, log, channels, uploader, udp_sender, channels_changed);
                if (channels_changed) writeChannelsJson(channels, log);
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(250));
        }

        g_shutdown = true;
        if (scan_thread.joinable()) scan_thread.join();
        if (spectrum_thread.joinable()) spectrum_thread.join();

        {
            std::lock_guard<std::mutex> lock(channels_mutex);
            for (auto& ch : channels) stopChannel(*ch, log);
            channels.clear();
            writeChannelsJson(channels, log);
        }
        uploader.stop();

        log.info("wsrx stopped");
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "ERROR: " << ex.what() << std::endl;
        return 1;
    }
}
