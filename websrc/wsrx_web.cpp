#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <fstream>
#include <limits>
#include <iomanip>
#include <filesystem>
#include <iostream>
#include <map>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <optional>
#include <set>
#include <array>
#include <condition_variable>
#include <poll.h>
#include <sys/time.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int) { g_stop = 1; }

static std::string format_local_time(std::time_t t) {
    std::tm out{};
    localtime_r(&t, &out);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%d.%m.%Y %H:%M:%S", &out);
    return buf;
}

static std::string format_sonde_time(const std::string &raw, std::time_t received_utc = 0) {
    int Y, M, D, h, m;
    double sec;

    if (std::sscanf(raw.c_str(), "%4d-%2d-%2dT%2d:%2d:%lf", &Y, &M, &D, &h, &m, &sec) == 6) {
        std::tm tm{};
        tm.tm_year = Y - 1900; tm.tm_mon = M - 1; tm.tm_mday = D;
        tm.tm_hour = h; tm.tm_min = m; tm.tm_sec = static_cast<int>(sec);
        return format_local_time(timegm(&tm));
    }

    if (std::sscanf(raw.c_str(), "%2d:%2d:%lf", &h, &m, &sec) == 3) {
        if (received_utc > 0) {
            std::tm day{};
            gmtime_r(&received_utc, &day);
            day.tm_hour = h; day.tm_min = m; day.tm_sec = static_cast<int>(sec);
            std::time_t t = timegm(&day);
            if (t - received_utc > 12 * 3600) t -= 86400;
            else if (received_utc - t > 12 * 3600) t += 86400;
            return format_local_time(t);
        }
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", h, m, static_cast<int>(sec));
        return buf;
    }
    return raw;
}

static std::string dirname_of(const std::string &path) {
    size_t pos = path.find_last_of('/');
    if (pos == std::string::npos) return ".";
    if (pos == 0) return "/";
    return path.substr(0, pos);
}

static std::string get_exe_dir(const char *argv0) {
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return dirname_of(buf);
    }
    char cwd[4096];
    if (getcwd(cwd, sizeof(cwd))) return std::string(cwd);
    return dirname_of(argv0 ? argv0 : ".");
}

static bool file_exists(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

static bool path_is_safe_static(const std::string &path) {
    if (path.empty()) return false;
    if (path[0] != '/') return false;
    if (path.find("..") != std::string::npos) return false;
    return true;
}

static std::string read_file(const std::string &path, size_t max_bytes = 512 * 1024) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    f.seekg(0, std::ios::end);
    std::streamoff len = f.tellg();
    if (len < 0) len = 0;
    std::streamoff start = 0;
    if (static_cast<size_t>(len) > max_bytes) start = len - static_cast<std::streamoff>(max_bytes);
    f.seekg(start, std::ios::beg);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static std::string ini_value(const std::string &ini_text, const std::string &key) {
    std::istringstream in(ini_text);
    std::string line;
    while (std::getline(in, line)) {
        size_t comment = line.find_first_of("#;");
        if (comment != std::string::npos) line = line.substr(0, comment);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq);
        size_t a = k.find_first_not_of(" \t");
        size_t b = k.find_last_not_of(" \t");
        if (a == std::string::npos) continue;
        k = k.substr(a, b - a + 1);
        if (k != key) continue;
        std::string v = line.substr(eq + 1);
        a = v.find_first_not_of(" \t");
        b = v.find_last_not_of(" \t");
        if (a == std::string::npos) return "";
        return v.substr(a, b - a + 1);
    }
    return "";
}

static std::string resolve_config_path(const std::string &base_dir, const std::string &value, const std::string &fallback_filename) {
    std::string v = value.empty() ? fallback_filename : value;
    if (!v.empty() && v[0] == '/') return v;
    return base_dir + "/" + v;
}

static std::string read_file_full(const std::string &path, size_t max_bytes = 1024 * 1024) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    f.seekg(0, std::ios::end);
    std::streamoff len = f.tellg();
    if (len < 0 || static_cast<size_t>(len) > max_bytes) return "";
    f.seekg(0, std::ios::beg);
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static std::mutex g_file_write_mutex;

static bool write_file_atomic(const std::string &path, const std::string &content) {
    std::lock_guard<std::mutex> lock(g_file_write_mutex);
    std::error_code ec;
    std::filesystem::create_directories(dirname_of(path), ec);
    std::string tmp = path + ".tmp";
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) return false;
    if (std::rename(tmp.c_str(), path.c_str()) != 0) return false;
    return true;
}

static std::string shell_quote(const std::string &s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

static std::string run_cmd(const std::string &cmd, int *exit_code = nullptr) {
    std::string data;
    FILE *fp = popen((cmd + " 2>&1").c_str(), "r");
    if (!fp) {
        if (exit_code) *exit_code = -1;
        return "popen failed";
    }
    char buf[4096];
    while (fgets(buf, sizeof(buf), fp)) data += buf;
    int rc = pclose(fp);
    if (exit_code) {
        if (WIFEXITED(rc)) *exit_code = WEXITSTATUS(rc);
        else *exit_code = rc;
    }
    return data;
}

static std::atomic<bool> g_update_running{false};

static bool run_detached_to_log(const std::string &cmd, const std::string &log_path) {
    std::error_code ec;
    std::filesystem::create_directories(dirname_of(log_path), ec);
    std::string full = cmd + " > " + shell_quote(log_path) + " 2>&1 < /dev/null &";
    return std::system(full.c_str()) == 0;
}

static std::string json_escape(const std::string &s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 32) {
                    char tmp[8];
                    snprintf(tmp, sizeof(tmp), "\\u%04x", c);
                    out += tmp;
                } else out += static_cast<char>(c);
        }
    }
    return out;
}

static std::map<std::string, std::string> parse_query(const std::string &q) {
    std::map<std::string, std::string> m;
    size_t pos = 0;
    while (pos < q.size()) {
        size_t amp = q.find('&', pos);
        std::string part = q.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos) m[part.substr(0, eq)] = part.substr(eq + 1);
        else if (!part.empty()) m[part] = "";
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return m;
}

static constexpr size_t kFollowHeadBytes = 64;

struct FileFollower {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t offset = 0;
    std::string head;
};

template <typename ResetFn, typename LineFn>
static void follow_file(FileFollower &ff, const std::string &path, const struct stat &st,
                        ResetFn &&on_reset, LineFn &&on_line, int unterminated_grace_sec) {
    bool reset = ff.ino != st.st_ino || ff.dev != st.st_dev || st.st_size < ff.offset;
    if (!reset && st.st_size == ff.offset) return;

    std::ifstream f(path, std::ios::binary);
    if (!f) return;

    if (!reset && !ff.head.empty()) {
        std::string now_head(ff.head.size(), '\0');
        f.read(&now_head[0], static_cast<std::streamsize>(now_head.size()));
        if (static_cast<size_t>(f.gcount()) != now_head.size() || now_head != ff.head) reset = true;
        f.clear();
    }
    if (reset) {
        ff = FileFollower{};
        ff.dev = st.st_dev;
        ff.ino = st.st_ino;
        on_reset();
    }
    if (ff.offset == 0) {
        char buf[kFollowHeadBytes];
        f.seekg(0);
        f.read(buf, sizeof(buf));
        ff.head.assign(buf, static_cast<size_t>(f.gcount()));
        f.clear();
    }

    f.seekg(ff.offset);
    off_t pos = ff.offset;
    std::string line;
    while (std::getline(f, line)) {
        if (f.eof()) {
            const bool complete_file = pos + static_cast<off_t>(line.size()) == st.st_size;
            if (unterminated_grace_sec >= 0 && complete_file && time(nullptr) - st.st_mtime >= unterminated_grace_sec) {
                pos += static_cast<off_t>(line.size());
                on_line(line);
            }
            break;
        }
        pos += static_cast<off_t>(line.size()) + 1;
        on_line(line);
    }
    ff.offset = pos;
}

struct App {
    std::string base_dir;
    std::string web_dir;
    std::string script;
    std::string log_file;
    std::string config_file;
    std::string whitelist_file;
    std::string blacklist_file;
    std::string spectrum_file;
    std::string peaks_file;
    std::string sondes_dir;
    std::string cpu_file;
    std::string version_file;
    std::string update_script;
    std::string update_log;
    std::string web_auth_user;
    std::string web_auth_pass;
};

struct StationPos {
    double lat = std::numeric_limits<double>::quiet_NaN();
    double lon = std::numeric_limits<double>::quiet_NaN();
    double alt = 0.0;
};

static std::mutex g_station_mutex;
static StationPos g_station;
static bool g_station_loaded = false;
static struct timespec g_station_mtime{};
static off_t g_station_size = -1;

static StationPos current_station(const App &app) {
    std::lock_guard<std::mutex> lock(g_station_mutex);
    struct stat st{};
    if (stat(app.config_file.c_str(), &st) != 0) return g_station;
    if (g_station_loaded && st.st_size == g_station_size &&
        st.st_mtim.tv_sec == g_station_mtime.tv_sec && st.st_mtim.tv_nsec == g_station_mtime.tv_nsec) {
        return g_station;
    }
    const std::string ini_text = read_file(app.config_file, 256 * 1024);
    const std::string lat_str = ini_value(ini_text, "lat");
    const std::string lon_str = ini_value(ini_text, "lon");
    const std::string alt_str = ini_value(ini_text, "alt");
    StationPos station;
    try { if (!lat_str.empty()) station.lat = std::stod(lat_str); } catch (...) {}
    try { if (!lon_str.empty()) station.lon = std::stod(lon_str); } catch (...) {}
    try { if (!alt_str.empty()) station.alt = std::stod(alt_str); } catch (...) {}
    g_station = station;
    g_station_loaded = true;
    g_station_mtime = st.st_mtim;
    g_station_size = st.st_size;
    return g_station;
}

static constexpr time_t kStatusRefreshSec = 15;

static std::string trim_copy(const std::string &s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string process_identity(const std::string &pid) {
    if (pid.empty() || pid.find_first_not_of("0123456789") != std::string::npos) return "-";
    const std::string proc = "/proc/" + pid;
    char buf[4096];
    const ssize_t n = readlink((proc + "/exe").c_str(), buf, sizeof(buf) - 1);
    if (n > 0) return std::string(buf, static_cast<size_t>(n));
    struct stat st{};
    return stat(proc.c_str(), &st) == 0 ? "?" : "-";
}

static std::string status_state_key(const App &app) {
    std::string key;
    for (const char *name : {"wsrx.pid", "wsrx-web.pid"}) {
        std::string pid;
        std::ifstream f(app.base_dir + "/pidfiles/" + name);
        if (f) std::getline(f, pid);
        pid = trim_copy(pid);
        key += pid + "=" + process_identity(pid) + "|";
    }
    return key;
}

static std::mutex g_status_mutex;
static bool g_status_valid = false;
static std::string g_status_key;
static time_t g_status_refreshed = 0;
static std::string g_status_raw;
static int g_status_rc = 0;

static void cached_script_status(const App &app, std::string &raw, int &rc) {
    const std::string key = status_state_key(app);
    std::lock_guard<std::mutex> lock(g_status_mutex);
    const time_t now = time(nullptr);
    if (!g_status_valid || key != g_status_key || now < g_status_refreshed ||
        now - g_status_refreshed >= kStatusRefreshSec) {
        int code = 0;
        g_status_raw = run_cmd(shell_quote(app.script) + " status", &code);
        g_status_rc = code;
        g_status_refreshed = now;
        g_status_valid = true;
        g_status_key = status_state_key(app);
    }
    raw = g_status_raw;
    rc = g_status_rc;
}

static void request_live_spectrum(const App &app) {
    static std::mutex m;
    static time_t last_touch = 0;
    const time_t now = time(nullptr);
    {
        std::lock_guard<std::mutex> lock(m);
        if (last_touch != 0 && now >= last_touch && now - last_touch < 5) return;
        last_touch = now;
    }
    const std::string marker = app.base_dir + "/data/live_spectrum.request";
    if (utimensat(AT_FDCWD, marker.c_str(), nullptr, 0) == 0) return;
    const int fd = open(marker.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (fd >= 0) close(fd);
}

static std::string http_date() {
    char buf[128];
    time_t t = time(nullptr);
    struct tm tm{};
    gmtime_r(&t, &tm);
    strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return buf;
}

static void send_response(int fd, int code, const std::string &type, const std::string &body) {
    std::string status = code == 200 ? "OK" : (code == 404 ? "Not Found" : (code == 405 ? "Method Not Allowed" : "Error"));
    std::ostringstream h;
    h << "HTTP/1.1 " << code << " " << status << "\r\n";
    h << "Date: " << http_date() << "\r\n";
    h << "Server: wsrx-web\r\n";
    h << "Content-Type: " << type << "; charset=utf-8\r\n";
    h << "Content-Length: " << body.size() << "\r\n";
    h << "Cache-Control: no-store\r\n";
    h << "Connection: close\r\n\r\n";
    std::string out = h.str() + body;
    send(fd, out.data(), out.size(), MSG_NOSIGNAL);
}

static std::string mime_type(const std::string &path) {
    if (path.size() >= 5 && path.substr(path.size() - 5) == ".html") return "text/html";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".css") return "text/css";
    if (path.size() >= 3 && path.substr(path.size() - 3) == ".js") return "application/javascript";
    if (path.size() >= 5 && path.substr(path.size() - 5) == ".json") return "application/json";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".svg") return "image/svg+xml";
    if (path.size() >= 4 && path.substr(path.size() - 4) == ".png") return "image/png";
    return "text/plain";
}

static std::string base64_decode(const std::string &in) {
    static const std::string chars =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<int> lut(256, -1);
    for (int i = 0; i < 64; ++i) lut[static_cast<unsigned char>(chars[i])] = i;
    std::string out;
    int val = 0, valb = -8;
    for (unsigned char c : in) {
        if (lut[c] == -1) break;
        val = (val << 6) + lut[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

static std::string get_header(const std::string &request, const std::string &header_name) {
    std::istringstream in(request);
    std::string line;
    std::getline(in, line);
    std::string lower_name = header_name;
    std::transform(lower_name.begin(), lower_name.end(), lower_name.begin(),
                    [](unsigned char c) { return std::tolower(c); });
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) break;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = line.substr(0, colon);
        std::transform(name.begin(), name.end(), name.begin(),
                        [](unsigned char c) { return std::tolower(c); });
        if (name == lower_name) {
            std::string val = line.substr(colon + 1);
            size_t a = val.find_first_not_of(" \t");
            return a == std::string::npos ? "" : val.substr(a);
        }
    }
    return "";
}

static void current_auth(const App &app, std::string &user, std::string &pass) {
    static std::mutex mtx;
    static time_t cached_mtime = 0;
    static bool cached = false;
    static std::string c_user, c_pass;
    std::lock_guard<std::mutex> lock(mtx);
    struct stat st {};
    if (stat(app.config_file.c_str(), &st) == 0) {
        if (!cached || st.st_mtime != cached_mtime) {
            const std::string ini_text = read_file(app.config_file, 256 * 1024);
            c_user = ini_value(ini_text, "web_auth_user");
            c_pass = ini_value(ini_text, "web_auth_password");
            cached_mtime = st.st_mtime;
            cached = true;
        }
    } else if (!cached) {
        c_user = app.web_auth_user;
        c_pass = app.web_auth_pass;
        cached = true;
    }
    user = c_user;
    pass = c_pass;
}

static bool check_auth(const App &app, const std::string &request) {
    std::string auth_user, auth_pass;
    current_auth(app, auth_user, auth_pass);
    if (auth_user.empty()) return true;
    std::string auth_header = get_header(request, "Authorization");
    const std::string prefix = "Basic ";
    if (auth_header.compare(0, prefix.size(), prefix) != 0) return false;
    std::string decoded = base64_decode(auth_header.substr(prefix.size()));
    size_t colon = decoded.find(':');
    if (colon == std::string::npos) return false;
    std::string user = decoded.substr(0, colon);
    std::string pass = decoded.substr(colon + 1);
    return user == auth_user && pass == auth_pass;
}

static void send_unauthorized(int fd) {
    const std::string body = "401 Unauthorized\n";
    std::ostringstream h;
    h << "HTTP/1.1 401 Unauthorized\r\n";
    h << "Date: " << http_date() << "\r\n";
    h << "Server: wsrx-web\r\n";
    h << "WWW-Authenticate: Basic realm=\"wsrx\"\r\n";
    h << "Content-Type: text/plain; charset=utf-8\r\n";
    h << "Content-Length: " << body.size() << "\r\n";
    h << "Cache-Control: no-store\r\n";
    h << "Connection: close\r\n\r\n";
    std::string out = h.str() + body;
    send(fd, out.data(), out.size(), MSG_NOSIGNAL);
}

static bool send_static_file(int fd, const App &app, const std::string &request_path) {
    if (!path_is_safe_static(request_path)) return false;
    std::string rel = request_path == "/" ? "/index.html" : request_path;
    std::string full = app.web_dir + rel;
    if (!file_exists(full)) return false;
    std::string body = read_file_full(full, 2 * 1024 * 1024);
    send_response(fd, 200, mime_type(full), body);
    return true;
}

static std::string tail_lines(const std::string &text, int lines) {
    if (lines <= 0) return text;
    int count = 0;
    for (auto it = text.rbegin(); it != text.rend(); ++it) {
        if (*it == '\n') {
            count++;
            if (count > lines) {
                return std::string(it.base(), text.end());
            }
        }
    }
    return text;
}

struct CpuTimes {
    unsigned long long idle = 0;
    unsigned long long total = 0;
};

static CpuTimes read_cpu_times() {
    CpuTimes t;
    std::ifstream f("/proc/stat");
    std::string line;
    if (!std::getline(f, line)) return t;
    std::istringstream iss(line);
    std::string cpu_label;
    unsigned long long user = 0, nice = 0, system = 0, idle = 0, iowait = 0,
                        irq = 0, softirq = 0, steal = 0, guest = 0, guest_nice = 0;
    iss >> cpu_label >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal >> guest >> guest_nice;
    t.idle = idle + iowait;
    t.total = user + nice + system + idle + iowait + irq + softirq + steal;
    return t;
}

static double cpu_usage_percent(const CpuTimes &prev, const CpuTimes &cur) {
    if (cur.total <= prev.total) return 0.0;
    unsigned long long d_total = cur.total - prev.total;
    unsigned long long d_idle = (cur.idle >= prev.idle) ? (cur.idle - prev.idle) : 0;
    double usage = (1.0 - static_cast<double>(d_idle) / static_cast<double>(d_total)) * 100.0;
    if (usage < 0.0) usage = 0.0;
    if (usage > 100.0) usage = 100.0;
    return usage;
}

static void cpu_monitor_thread(App app) {
    std::error_code ec;
    std::filesystem::create_directories(dirname_of(app.cpu_file), ec);

    CpuTimes prev = read_cpu_times();
    std::vector<double> samples;

    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        if (g_stop) break;

        CpuTimes cur = read_cpu_times();
        double pct = cpu_usage_percent(prev, cur);
        prev = cur;
        samples.push_back(pct);

        if (samples.size() >= 3) {
            double avg = 0.0;
            for (double s : samples) avg += s;
            avg /= static_cast<double>(samples.size());
            samples.clear();

            std::ostringstream js;
            js << "{\"cpu_percent\":" << std::fixed << std::setprecision(1) << avg
               << ",\"timestamp\":" << static_cast<long long>(time(nullptr)) << "}";

            std::string tmp = app.cpu_file + ".tmp";
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            if (out) {
                out << js.str();
                out.close();
                std::rename(tmp.c_str(), app.cpu_file.c_str());
            }
        }
    }
}

static std::optional<double> extract_json_number(const std::string &line, const std::string &key) {
    std::string needle = "\"" + key + "\"";
    size_t p = line.find(needle);
    if (p == std::string::npos) return std::nullopt;
    p = line.find(':', p + needle.size());
    if (p == std::string::npos) return std::nullopt;
    ++p;
    while (p < line.size() && std::isspace(static_cast<unsigned char>(line[p]))) ++p;
    size_t e = p;
    while (e < line.size() && (std::isdigit(static_cast<unsigned char>(line[e])) || line[e] == '-' || line[e] == '+' || line[e] == '.')) ++e;
    if (e == p) return std::nullopt;
    try { return std::stod(line.substr(p, e - p)); } catch (...) { return std::nullopt; }
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static void append_utf8(std::string &out, unsigned int cp) {
    if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

static std::optional<unsigned int> read_unicode_escape(const std::string &line, size_t &p) {
    if (p + 5 >= line.size() || line[p] != '\\' || line[p + 1] != 'u') return std::nullopt;
    int h0 = hex_val(line[p + 2]), h1 = hex_val(line[p + 3]), h2 = hex_val(line[p + 4]), h3 = hex_val(line[p + 5]);
    if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return std::nullopt;
    unsigned int cp = (static_cast<unsigned int>(h0) << 12) | (static_cast<unsigned int>(h1) << 8) |
                       (static_cast<unsigned int>(h2) << 4) | static_cast<unsigned int>(h3);
    p += 5;
    return cp;
}

static std::optional<std::string> extract_json_string(const std::string &line, const std::string &key) {
    std::string needle = "\"" + key + "\"";
    size_t p = line.find(needle);
    if (p == std::string::npos) return std::nullopt;
    p = line.find(':', p + needle.size());
    if (p == std::string::npos) return std::nullopt;
    p = line.find('"', p + 1);
    if (p == std::string::npos) return std::nullopt;
    ++p;
    std::string out;
    for (; p < line.size(); ++p) {
        char c = line[p];
        if (c == '"') return out;
        if (c != '\\' || p + 1 >= line.size()) {
            out.push_back(c);
            continue;
        }

        size_t up = p;
        if (auto cp = read_unicode_escape(line, up)) {
            unsigned int codepoint = *cp;
            if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                size_t np = up + 1;
                if (auto low = read_unicode_escape(line, np); low && *low >= 0xDC00 && *low <= 0xDFFF) {
                    codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (*low - 0xDC00);
                    up = np;
                }
            }
            append_utf8(out, codepoint);
            p = up;
            continue;
        }

        char next = line[p + 1];
        switch (next) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': out.push_back('\r'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            default: out.push_back(next); break;
        }
        ++p;
    }
    return std::nullopt;
}

static std::string strip_json_ext(const std::string &name) {
    if (name.size() > 5 && name.substr(name.size() - 5) == ".json") return name.substr(0, name.size() - 5);
    return name;
}

static double haversine_km(double lat1, double lon1, double lat2, double lon2) {
    constexpr double R = 6371.0088;
    constexpr double kPi = 3.14159265358979323846;
    const double dlat = (lat2 - lat1) * kPi / 180.0;
    const double dlon = (lon2 - lon1) * kPi / 180.0;
    const double a = std::sin(dlat / 2) * std::sin(dlat / 2) +
                      std::cos(lat1 * kPi / 180.0) * std::cos(lat2 * kPi / 180.0) *
                      std::sin(dlon / 2) * std::sin(dlon / 2);
    const double c = 2 * std::atan2(std::sqrt(a), std::sqrt(1 - a));
    return R * c;
}

static double bearing_deg(double lat1, double lon1, double lat2, double lon2) {
    constexpr double kPi = 3.14159265358979323846;
    const double phi1 = lat1 * kPi / 180.0;
    const double phi2 = lat2 * kPi / 180.0;
    const double dlon = (lon2 - lon1) * kPi / 180.0;
    const double y = std::sin(dlon) * std::cos(phi2);
    const double x = std::cos(phi1) * std::sin(phi2) - std::sin(phi1) * std::cos(phi2) * std::cos(dlon);
    double deg = std::atan2(y, x) * 180.0 / kPi;
    if (deg < 0) deg += 360.0;
    return deg;
}

static double elevation_deg(double lat1, double lon1, double alt1, double lat2, double lon2, double alt2) {
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kEarthRadius = 6371000.0;
    const double phi1 = lat1 * kPi / 180.0;
    const double phi2 = lat2 * kPi / 180.0;
    const double dlon = (lon2 - lon1) * kPi / 180.0;
    const double central_angle = std::acos(
        std::max(-1.0, std::min(1.0,
            std::sin(phi1) * std::sin(phi2) + std::cos(phi1) * std::cos(phi2) * std::cos(dlon))));

    const double ta = kEarthRadius + alt1;
    const double tb = kEarthRadius + alt2;
    const double ea = std::cos(central_angle) * tb - ta;
    const double eb = std::sin(central_angle) * tb;
    return std::atan2(ea, eb) * 180.0 / kPi;
}

static std::string sanitize_serial(const std::string &s) {
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else out.push_back('_');
    }
    if (out.empty()) out = "unknown";
    return out;
}

static std::mutex g_launchsite_mutex;
static std::map<std::string, std::string> g_launchsite_cache;
static std::set<std::string> g_launchsite_pending;

static void fetchLaunchsiteBackground(std::string serial) {
    const std::string safe_serial = sanitize_serial(serial);
    const std::string url = "http://api.wettersonde.net/sonde.php?sonde=" + safe_serial + "&wsrx=1";
    const std::string body = run_cmd("curl -fsS -m 6 " + shell_quote(url));
    std::string site;
    if (auto s = extract_json_string(body, "launchsite")) site = *s;

    std::lock_guard<std::mutex> lock(g_launchsite_mutex);
    g_launchsite_cache[serial] = site;
    g_launchsite_pending.erase(serial);
}

static std::optional<std::string> getLaunchsiteCached(const std::string &serial) {
    std::lock_guard<std::mutex> lock(g_launchsite_mutex);
    auto it = g_launchsite_cache.find(serial);
    if (it != g_launchsite_cache.end()) return it->second;
    if (g_launchsite_pending.insert(serial).second) {
        std::thread(fetchLaunchsiteBackground, serial).detach();
    }
    return std::nullopt;
}

static std::optional<std::string> json_parse_string_at(const std::string &s, size_t &pos) {
    if (pos >= s.size() || s[pos] != '"') return std::nullopt;
    size_t p = pos + 1;
    std::string out;
    for (; p < s.size(); ++p) {
        char c = s[p];
        if (c == '"') { pos = p + 1; return out; }
        if (c != '\\' || p + 1 >= s.size()) {
            out.push_back(c);
            continue;
        }

        size_t up = p;
        if (auto cp = read_unicode_escape(s, up)) {
            unsigned int codepoint = *cp;
            if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
                size_t np = up + 1;
                if (auto low = read_unicode_escape(s, np); low && *low >= 0xDC00 && *low <= 0xDFFF) {
                    codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (*low - 0xDC00);
                    up = np;
                }
            }
            append_utf8(out, codepoint);
            p = up;
            continue;
        }

        char next = s[p + 1];
        switch (next) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': out.push_back('\r'); break;
            case 'b': out.push_back('\b'); break;
            case 'f': out.push_back('\f'); break;
            case '/': out.push_back('/'); break;
            default: out.push_back(next); break;
        }
        ++p;
    }
    return std::nullopt;
}

struct JsonValue {
    enum class Type { Null, Bool, Number, String, Array, Object } type = Type::Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonValue> arr;
    std::map<std::string, JsonValue> obj;

    bool isArray() const { return type == Type::Array; }
    bool isObject() const { return type == Type::Object; }
    bool isNumber() const { return type == Type::Number; }
    bool isString() const { return type == Type::String; }

    const JsonValue *get(const std::string &key) const {
        if (type != Type::Object) return nullptr;
        auto it = obj.find(key);
        return it == obj.end() ? nullptr : &it->second;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string &s) : s_(s) {}

    std::optional<JsonValue> parse() {
        skipWs();
        return parseValue();
    }

private:
    const std::string &s_;
    size_t p_ = 0;

    void skipWs() {
        while (p_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[p_]))) ++p_;
    }

    std::optional<JsonValue> parseValue() {
        skipWs();
        if (p_ >= s_.size()) return std::nullopt;
        char c = s_[p_];
        if (c == '{') return parseObject();
        if (c == '[') return parseArray();
        if (c == '"') return parseStringValue();
        if (c == 't' || c == 'f') return parseBool();
        if (c == 'n') return parseNull();
        return parseNumber();
    }

    std::optional<JsonValue> parseStringValue() {
        auto str = json_parse_string_at(s_, p_);
        if (!str) return std::nullopt;
        JsonValue v;
        v.type = JsonValue::Type::String;
        v.str = *str;
        return v;
    }

    std::optional<JsonValue> parseBool() {
        if (s_.compare(p_, 4, "true") == 0) { p_ += 4; JsonValue v; v.type = JsonValue::Type::Bool; v.b = true; return v; }
        if (s_.compare(p_, 5, "false") == 0) { p_ += 5; JsonValue v; v.type = JsonValue::Type::Bool; v.b = false; return v; }
        return std::nullopt;
    }

    std::optional<JsonValue> parseNull() {
        if (s_.compare(p_, 4, "null") == 0) { p_ += 4; JsonValue v; v.type = JsonValue::Type::Null; return v; }
        return std::nullopt;
    }

    std::optional<JsonValue> parseNumber() {
        size_t start = p_;
        if (p_ < s_.size() && (s_[p_] == '-' || s_[p_] == '+')) ++p_;
        while (p_ < s_.size() && (std::isdigit(static_cast<unsigned char>(s_[p_])) || s_[p_] == '.' ||
               s_[p_] == 'e' || s_[p_] == 'E' || s_[p_] == '+' || s_[p_] == '-')) ++p_;
        if (p_ == start) return std::nullopt;
        try {
            JsonValue v;
            v.type = JsonValue::Type::Number;
            v.num = std::stod(s_.substr(start, p_ - start));
            return v;
        } catch (...) {
            return std::nullopt;
        }
    }

    std::optional<JsonValue> parseArray() {
        ++p_;
        JsonValue v;
        v.type = JsonValue::Type::Array;
        skipWs();
        if (p_ < s_.size() && s_[p_] == ']') { ++p_; return v; }
        while (true) {
            auto elem = parseValue();
            if (!elem) return std::nullopt;
            v.arr.push_back(std::move(*elem));
            skipWs();
            if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
            if (p_ < s_.size() && s_[p_] == ']') { ++p_; break; }
            return std::nullopt;
        }
        return v;
    }

    std::optional<JsonValue> parseObject() {
        ++p_;
        JsonValue v;
        v.type = JsonValue::Type::Object;
        skipWs();
        if (p_ < s_.size() && s_[p_] == '}') { ++p_; return v; }
        while (true) {
            skipWs();
            if (p_ >= s_.size() || s_[p_] != '"') return std::nullopt;
            auto key = json_parse_string_at(s_, p_);
            if (!key) return std::nullopt;
            skipWs();
            if (p_ >= s_.size() || s_[p_] != ':') return std::nullopt;
            ++p_;
            auto val = parseValue();
            if (!val) return std::nullopt;
            v.obj[*key] = std::move(*val);
            skipWs();
            if (p_ < s_.size() && s_[p_] == ',') { ++p_; continue; }
            if (p_ < s_.size() && s_[p_] == '}') { ++p_; break; }
            return std::nullopt;
        }
        return v;
    }
};

static bool is_running_wsrx(long pid) {
    if (pid <= 0) return false;
    std::ifstream f("/proc/" + std::to_string(pid) + "/comm");
    std::string comm;
    if (!f || !std::getline(f, comm)) return false;
    return comm == "wsrx";
}

static std::string active_channels_json(const App &app, bool details = false) {
    const std::string body = read_file_full(app.base_dir + "/data/channels.json", 256 * 1024);
    if (body.empty()) return "[]";
    JsonParser parser(body);
    auto root = parser.parse();
    if (!root || !root->isObject()) return "[]";
    const JsonValue *pid = root->get("pid");
    if (!pid || !pid->isNumber() || !is_running_wsrx(static_cast<long>(pid->num))) return "[]";
    const JsonValue *channels = root->get("channels");
    if (!channels || !channels->isArray()) return "[]";

    std::ostringstream js;
    js << "[";
    bool first = true;
    for (const auto &ch : channels->arr) {
        const JsonValue *freq = ch.get("frequency");
        if (!freq || !freq->isString()) continue;
        if (!first) js << ",";
        first = false;
        if (!details) {
            js << "\"" << json_escape(freq->str) << "\"";
            continue;
        }
        const JsonValue *dec = ch.get("decoder");
        const JsonValue *fixed = ch.get("fixed");
        const JsonValue *recv = ch.get("receiving");
        js << "{\"frequency\":\"" << json_escape(freq->str) << "\""
           << ",\"decoder\":\"" << json_escape(dec && dec->isString() ? dec->str : "") << "\""
           << ",\"fixed\":" << (fixed && fixed->type == JsonValue::Type::Bool && fixed->b ? "true" : "false")
           << ",\"receiving\":" << (recv && recv->type == JsonValue::Type::Bool && recv->b ? "true" : "false") << "}";
    }
    js << "]";
    return js.str();
}

struct SondeFrame {
    double lat = std::numeric_limits<double>::quiet_NaN();
    double lon = std::numeric_limits<double>::quiet_NaN();
    double alt = std::numeric_limits<double>::quiet_NaN();
    double v_speed = std::numeric_limits<double>::quiet_NaN();
    std::string datetime;
};

static constexpr size_t kTailFrames = 6;

struct SondeLogSummary {
    std::string type;
    bool type_is_subtype = false;
    bool subtype_specific = false;
    std::string first_time;
    std::string last_time;
    std::string last_time_raw;
    double first_alt = std::numeric_limits<double>::quiet_NaN();
    double last_alt = std::numeric_limits<double>::quiet_NaN();
    double last_lat = std::numeric_limits<double>::quiet_NaN();
    double last_lon = std::numeric_limits<double>::quiet_NaN();
    double frequency_mhz = std::numeric_limits<double>::quiet_NaN();
    double last_vel_h = std::numeric_limits<double>::quiet_NaN();
    double last_vel_v = std::numeric_limits<double>::quiet_NaN();
    long frames = 0;
    bool first_valid = true;
    std::string track_json;
    std::deque<SondeFrame> tail;
};

struct CachedSondeLog {
    FileFollower follower;
    SondeLogSummary summary;
};

static std::mutex g_sonde_cache_mutex;
static std::map<std::string, CachedSondeLog> g_sonde_cache;

static bool looksLikeSondeSubtypeName(const std::string& s) {
    if (s.empty()) return false;
    for (unsigned char c : s) {
        if (c < '0' || c > '9') return true;
    }
    return false;
}

static bool isGenericSubtype(const std::string &subtype, const std::string &line) {
    auto t = extract_json_string(line, "type");
    return t && *t == subtype;
}

static void sonde_summary_add_line(SondeLogSummary &s, const std::string &line) {
    if (line.find('{') == std::string::npos) return;
    s.frames++;
    if (auto t = extract_json_string(line, "subtype"); t && looksLikeSondeSubtypeName(*t)) {
        const bool generic = isGenericSubtype(*t, line);
        if (!generic || !s.subtype_specific) {
            s.type = *t;
            s.type_is_subtype = true;
            if (!generic) s.subtype_specific = true;
        }
    } else if (!s.type_is_subtype && s.type.empty()) {
        if (auto t2 = extract_json_string(line, "type")) s.type = *t2;
    }
    auto alt = extract_json_number(line, "alt");
    if (!alt) alt = extract_json_number(line, "altitude");
    auto dt = extract_json_string(line, "datetime");
    if (!dt) dt = extract_json_string(line, "time");
    auto lat = extract_json_number(line, "lat");
    if (!lat) lat = extract_json_number(line, "latitude");
    auto lon = extract_json_number(line, "lon");
    if (!lon) lon = extract_json_number(line, "longitude");
    auto freq = extract_json_number(line, "wsrx_frequency");
    auto vel_h = extract_json_number(line, "vel_h");
    auto vel_v = extract_json_number(line, "vel_v");

    if (s.first_valid) {
        if (alt) s.first_alt = *alt;
        if (dt) s.first_time = *dt;
        s.first_valid = false;
    }
    if (alt) s.last_alt = *alt;

    if (dt) {
        s.last_time_raw = *dt;
        s.last_time = format_sonde_time(*dt);
    }

    if (lat) s.last_lat = *lat;
    if (lon) s.last_lon = *lon;
    if (freq) s.frequency_mhz = *freq;
    if (vel_h) s.last_vel_h = *vel_h;
    if (vel_v) s.last_vel_v = *vel_v;

    if (lat && lon) {
        std::ostringstream tp;
        tp << "[" << std::fixed << std::setprecision(6) << *lat << "," << *lon << ",";
        if (alt && std::isfinite(*alt)) tp << std::setprecision(1) << *alt; else tp << "null";
        tp << ",\"" << json_escape(dt ? *dt : std::string()) << "\"]";
        if (!s.track_json.empty()) s.track_json += ',';
        s.track_json += tp.str();
    }

    SondeFrame fr;
    if (lat) fr.lat = *lat;
    if (lon) fr.lon = *lon;
    if (alt) fr.alt = *alt;
    if (vel_v) fr.v_speed = *vel_v;
    if (dt) fr.datetime = *dt;
    s.tail.push_back(std::move(fr));
    if (s.tail.size() > kTailFrames) s.tail.pop_front();
}

static const SondeLogSummary *sonde_cache_refresh_locked(const std::string &path) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        g_sonde_cache.erase(path);
        return nullptr;
    }
    CachedSondeLog &c = g_sonde_cache[path];
    follow_file(c.follower, path, st,
                [&c] { c.summary = SondeLogSummary{}; },
                [&c](const std::string &line) { sonde_summary_add_line(c.summary, line); },
                2);
    return &c.summary;
}

static std::vector<SondeFrame> sonde_tail_frames(const std::string &path) {
    std::lock_guard<std::mutex> lock(g_sonde_cache_mutex);
    const SondeLogSummary *s = sonde_cache_refresh_locked(path);
    if (s == nullptr) return {};
    return std::vector<SondeFrame>(s->tail.begin(), s->tail.end());
}

static bool sonde_is_descending(const std::vector<SondeFrame> &frames) {
    if (frames.empty()) return false;

    size_t start = frames.size() > 6 ? frames.size() - 6 : 0;
    double firstAlt = std::numeric_limits<double>::quiet_NaN();
    double lastAlt = std::numeric_limits<double>::quiet_NaN();
    int seen = 0;
    for (size_t i = start; i < frames.size(); ++i) {
        if (!std::isfinite(frames[i].alt)) continue;
        if (!std::isfinite(firstAlt)) firstAlt = frames[i].alt;
        lastAlt = frames[i].alt;
        ++seen;
    }
    if (seen >= 2 && std::isfinite(firstAlt) && std::isfinite(lastAlt)) {
        return lastAlt < firstAlt - 1.0;
    }
    if (std::isfinite(frames.back().v_speed)) return frames.back().v_speed < 0;
    return false;
}

static double burst_descent_factor(double burst_calc) {
    double f = 0.0;
    if (burst_calc < 30000) f = ((burst_calc - 20000) * (0.15 - 0.3) / (30000 - 20000)) + 0.3;
    if (burst_calc < 20000) f = ((burst_calc - 10000) * (0.3 - 0.5) / (20000 - 10000)) + 0.5;
    if (burst_calc < 10000) f = ((burst_calc - 8000) * (0.5 - 0.6) / (10000 - 8000)) + 0.6;
    if (burst_calc < 8000)  f = ((burst_calc - 6000) * (0.6 - 0.75) / (8000 - 6000)) + 0.75;
    if (burst_calc < 6000)  f = ((burst_calc - 3000) * (0.75 - 0.95) / (6000 - 3000)) + 0.95;
    if (burst_calc < 3000)  f = ((burst_calc - 2000) * (0.95 - 0.98) / (3000 - 2000)) + 0.98;
    if (burst_calc < 2000)  f = (burst_calc - 1000) * (0.98 - 1) / (2000 - 1000) + 1;
    return f;
}

static std::string predict_cache_path(const App &app, const std::string &serial) {
    return app.base_dir + "/data/prediction/" + sanitize_serial(serial) + ".json";
}

static void update_prediction_for_sonde(const App &app, const std::string &serial, const std::vector<SondeFrame> &frames) {
    if (frames.empty()) return;
    const SondeFrame &last = frames.back();
    if (!std::isfinite(last.lat) || !std::isfinite(last.lon) || !std::isfinite(last.alt) || !std::isfinite(last.v_speed)) return;
    if (last.alt >= 25000.0) return;
    if (!sonde_is_descending(frames)) return;

    double longitude = last.lon < 0 ? last.lon + 360.0 : last.lon;
    double burst_calc = last.alt - 42.0;
    double burst_faktor = burst_descent_factor(burst_calc);
    double v_speed_abs = std::abs(std::round(last.v_speed));

    double ascent_rate_req = std::max(0.1, v_speed_abs);
    double descent_rate_req = std::max(0.1, std::round(v_speed_abs * burst_faktor));
    double burst_altitude_req = std::max(200.0, std::round(burst_calc));
    double launch_altitude_req = std::max(0.0, std::round(last.alt - 49.0));

    char dtbuf[64];
    time_t t = time(nullptr);
    struct tm tm{};
    gmtime_r(&t, &tm);
    strftime(dtbuf, sizeof(dtbuf), "%Y-%m-%dT%H:%M:%SZ", &tm);

    std::ostringstream q;
    q << "https://predict.wettersonde.net/?launch_latitude=" << std::fixed << std::setprecision(6) << last.lat
      << "&launch_longitude=" << longitude
      << "&launch_altitude=" << std::setprecision(0) << launch_altitude_req
      << "&launch_datetime=" << dtbuf
      << "&ascent_rate=" << std::setprecision(2) << ascent_rate_req
      << "&burst_altitude=" << std::setprecision(0) << burst_altitude_req
      << "&descent_rate=" << std::setprecision(2) << descent_rate_req;

    std::string body = run_cmd("curl -fsS -m 15 " + shell_quote(q.str()));
    if (body.empty()) return;

    JsonParser parser(body);
    auto parsed = parser.parse();
    if (!parsed || !parsed->isObject() || !parsed->get("prediction") || !parsed->get("prediction")->isArray()) {
        std::cerr << "wsrx-web: prediction request failed for " << serial << " (query=" << q.str() << ")\n";
        return;
    }

    write_file_atomic(predict_cache_path(app, serial), body);
}

struct PredictionOutput {
    std::vector<std::array<double, 3>> track;
    bool has_landing = false;
    double landing_lat = std::numeric_limits<double>::quiet_NaN();
    double landing_lon = std::numeric_limits<double>::quiet_NaN();
    double landing_alt = std::numeric_limits<double>::quiet_NaN();
    std::string landing_time;
};

static std::optional<PredictionOutput> extract_prediction_output(const JsonValue &root) {
    const JsonValue *stages = root.get("prediction");
    if (!stages || !stages->isArray()) return std::nullopt;

    PredictionOutput out;

    for (const auto &stage : stages->arr) {
        const JsonValue *traj = stage.get("trajectory");
        if (!traj || !traj->isArray()) continue;
        for (const auto &pt : traj->arr) {
            const JsonValue *lat = pt.get("latitude");
            const JsonValue *lon = pt.get("longitude");
            const JsonValue *alt = pt.get("altitude");
            if (!lat || !lon || !lat->isNumber() || !lon->isNumber()) continue;
            double lo = lon->num;
            if (lo > 180) lo -= 360;
            double al = (alt && alt->isNumber()) ? alt->num : std::numeric_limits<double>::quiet_NaN();
            out.track.push_back({lat->num, lo, al});
        }
    }

    for (const auto &stage : stages->arr) {
        const JsonValue *stageName = stage.get("stage");
        if (!stageName || !stageName->isString() || stageName->str != "descent") continue;
        const JsonValue *traj = stage.get("trajectory");
        if (!traj || !traj->isArray() || traj->arr.empty()) continue;
        const JsonValue &pt = traj->arr.back();
        const JsonValue *lat = pt.get("latitude");
        const JsonValue *lon = pt.get("longitude");
        if (lat && lon && lat->isNumber() && lon->isNumber()) {
            out.has_landing = true;
            out.landing_lat = lat->num;
            out.landing_lon = lon->num > 180 ? lon->num - 360 : lon->num;
            const JsonValue *alt = pt.get("altitude");
            out.landing_alt = (alt && alt->isNumber()) ? alt->num : std::numeric_limits<double>::quiet_NaN();
            const JsonValue *dtv = pt.get("datetime");
            if (dtv && dtv->isString()) out.landing_time = dtv->str;
        }
        break;
    }

    if (out.track.empty()) return std::nullopt;
    return out;
}

static std::string build_prediction_json(const std::string &path) {
    std::string body = read_file_full(path, 2 * 1024 * 1024);
    if (body.empty()) return "null";

    JsonParser parser(body);
    auto parsed = parser.parse();
    if (!parsed) return "null";
    auto out = extract_prediction_output(*parsed);
    if (!out) return "null";

    std::ostringstream js;
    js << "{\"track\":[";
    for (size_t i = 0; i < out->track.size(); ++i) {
        if (i) js << ",";
        const auto &p = out->track[i];
        js << "[" << std::fixed << std::setprecision(6) << p[0] << "," << p[1] << ",";
        if (std::isfinite(p[2])) js << std::setprecision(1) << p[2]; else js << "null";
        js << "]";
    }
    js << "]";
    js << ",\"landing\":";
    if (out->has_landing) {
        js << "{\"lat\":" << std::fixed << std::setprecision(6) << out->landing_lat
           << ",\"lon\":" << out->landing_lon
           << ",\"alt\":";
        if (std::isfinite(out->landing_alt)) js << std::setprecision(1) << out->landing_alt; else js << "null";
        js << ",\"time\":\"" << json_escape(out->landing_time) << "\"}";
    } else {
        js << "null";
    }
    js << "}";
    return js.str();
}

struct CachedPredictionJson {
    dev_t dev = 0;
    ino_t ino = 0;
    off_t size = 0;
    struct timespec mtime{};
    time_t last_used = 0;
    std::string json;
};

static std::mutex g_prediction_json_mutex;
static std::map<std::string, CachedPredictionJson> g_prediction_json_cache;

static std::string prediction_json_for_serial(const App &app, const std::string &serial) {
    const std::string path = predict_cache_path(app, serial);
    const time_t now = time(nullptr);
    struct stat st{};
    if (stat(path.c_str(), &st) != 0) {
        std::lock_guard<std::mutex> lock(g_prediction_json_mutex);
        g_prediction_json_cache.erase(path);
        return "null";
    }
    {
        std::lock_guard<std::mutex> lock(g_prediction_json_mutex);
        auto it = g_prediction_json_cache.find(path);
        if (it != g_prediction_json_cache.end() && it->second.dev == st.st_dev && it->second.ino == st.st_ino &&
            it->second.size == st.st_size && it->second.mtime.tv_sec == st.st_mtim.tv_sec &&
            it->second.mtime.tv_nsec == st.st_mtim.tv_nsec) {
            it->second.last_used = now;
            return it->second.json;
        }
    }

    std::string json = build_prediction_json(path);

    std::lock_guard<std::mutex> lock(g_prediction_json_mutex);
    for (auto it = g_prediction_json_cache.begin(); it != g_prediction_json_cache.end();) {
        if (now - it->second.last_used > 3600) it = g_prediction_json_cache.erase(it);
        else ++it;
    }
    CachedPredictionJson &c = g_prediction_json_cache[path];
    c.dev = st.st_dev;
    c.ino = st.st_ino;
    c.size = st.st_size;
    c.mtime = st.st_mtim;
    c.last_used = now;
    c.json = json;
    return json;
}

static bool serial_is_undecoded(const std::string &serial) {
    int run = 0;
    for (unsigned char c : serial) {
        if (c == 'x' || c == 'X') {
            if (++run >= 4) return true;
        } else {
            run = 0;
        }
    }
    return false;
}

static void prediction_scheduler_thread(App app) {
    namespace fs = std::filesystem;
    const long long PREDICTION_ACTIVE_MAX_AGE_SEC = 180;
    const long long PREDICT_MIN_INTERVAL_SEC = 30;

    while (!g_stop) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        if (g_stop) break;

        std::error_code ec;
        if (!fs::exists(app.sondes_dir, ec) || !fs::is_directory(app.sondes_dir, ec)) continue;

        const std::time_t now = std::time(nullptr);

        for (const auto &entry : fs::directory_iterator(app.sondes_dir, ec)) {
            if (ec) break;
            if (g_stop) break;
            std::error_code fec;
            if (!entry.is_regular_file(fec)) continue;
            auto path = entry.path();
            if (path.extension() != ".json") continue;

            std::error_code mtime_ec;
            auto ftime = entry.last_write_time(mtime_ec);
            if (mtime_ec) continue;
            auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            std::time_t modified = std::chrono::system_clock::to_time_t(sctp);
            if ((now - modified) > PREDICTION_ACTIVE_MAX_AGE_SEC) continue;

            std::string serial = strip_json_ext(path.filename().string());
            if (serial_is_undecoded(serial)) continue;

            struct stat cache_st{};
            std::string cache_path = predict_cache_path(app, serial);
            bool have_cache = stat(cache_path.c_str(), &cache_st) == 0;
            if (have_cache && (now - cache_st.st_mtime) < PREDICT_MIN_INTERVAL_SEC) continue;

            update_prediction_for_sonde(app, serial, sonde_tail_frames(path.string()));
        }
    }
}

static std::string radiosondes_json(const App &app, long long max_age_sec, bool include_track = false) {
    namespace fs = std::filesystem;
    struct Item {
        std::string serial;
        uintmax_t size = 0;
        std::time_t modified = 0;
        const SondeLogSummary *s = nullptr;
    };

    std::vector<Item> items;
    std::error_code ec;
    if (!fs::exists(app.sondes_dir, ec) || !fs::is_directory(app.sondes_dir, ec)) {
        return "{\"radiosondes\":[],\"message\":\"logs/sondes not found yet\"}";
    }

    const std::time_t now = std::time(nullptr);

    std::lock_guard<std::mutex> cache_lock(g_sonde_cache_mutex);
    std::set<std::string> present;

    for (const auto &entry : fs::directory_iterator(app.sondes_dir, ec)) {
        if (ec) break;
        std::error_code fec;
        if (!entry.is_regular_file(fec)) continue;
        auto path = entry.path();
        if (path.extension() != ".json") continue;
        present.insert(path.string());

        Item item;
        item.serial = strip_json_ext(path.filename().string());
        if (serial_is_undecoded(item.serial)) continue;
        item.size = entry.file_size(fec);

        std::error_code mtime_ec;
        auto ftime = entry.last_write_time(mtime_ec);
        if (!mtime_ec) {
            auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
            item.modified = std::chrono::system_clock::to_time_t(sctp);
        }

        if (max_age_sec > 0 && item.modified > 0 && (now - item.modified) > max_age_sec) continue;

        item.s = sonde_cache_refresh_locked(path.string());
        if (item.s != nullptr && item.s->frames > 0) items.push_back(std::move(item));
    }

    for (auto it = g_sonde_cache.begin(); it != g_sonde_cache.end();) {
        if (present.count(it->first) != 0) ++it;
        else it = g_sonde_cache.erase(it);
    }

    std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) {
        return a.modified > b.modified;
    });

    const StationPos station = current_station(app);
    std::ostringstream js;
    js << "{\"radiosondes\":[";
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &item = items[i];
        const SondeLogSummary &it = *item.s;
        if (i) js << ",";
        js << "{\"serial\":\"" << json_escape(item.serial) << "\"";
        js << ",\"type\":\"" << json_escape(it.type) << "\"";
        js << ",\"frames\":" << it.frames;
        js << ",\"size\":" << item.size;
        js << ",\"first_altitude\":";
        if (std::isfinite(it.first_alt)) js << std::fixed << std::setprecision(1) << it.first_alt; else js << "null";
        js << ",\"last_altitude\":";
        if (std::isfinite(it.last_alt)) js << std::fixed << std::setprecision(1) << it.last_alt; else js << "null";
        js << ",\"last_latitude\":";
        if (std::isfinite(it.last_lat)) js << std::fixed << std::setprecision(6) << it.last_lat; else js << "null";
        js << ",\"last_longitude\":";
        if (std::isfinite(it.last_lon)) js << std::fixed << std::setprecision(6) << it.last_lon; else js << "null";
        js << ",\"frequency\":";
        if (std::isfinite(it.frequency_mhz)) js << std::fixed << std::setprecision(3) << it.frequency_mhz; else js << "null";
        js << ",\"vel_h\":";
        if (std::isfinite(it.last_vel_h)) js << std::fixed << std::setprecision(2) << it.last_vel_h; else js << "null";
        js << ",\"vel_v\":";
        if (std::isfinite(it.last_vel_v)) js << std::fixed << std::setprecision(2) << it.last_vel_v; else js << "null";
        js << ",\"distance_km\":";
        if (std::isfinite(it.last_lat) && std::isfinite(it.last_lon) &&
            std::isfinite(station.lat) && std::isfinite(station.lon)) {
            js << std::fixed << std::setprecision(1)
               << haversine_km(station.lat, station.lon, it.last_lat, it.last_lon);
        } else {
            js << "null";
        }
        js << ",\"bearing_deg\":";
        if (std::isfinite(it.last_lat) && std::isfinite(it.last_lon) &&
            std::isfinite(station.lat) && std::isfinite(station.lon)) {
            js << std::fixed << std::setprecision(0)
               << bearing_deg(station.lat, station.lon, it.last_lat, it.last_lon);
        } else {
            js << "null";
        }
        js << ",\"elevation_deg\":";
        if (std::isfinite(it.last_lat) && std::isfinite(it.last_lon) && std::isfinite(it.last_alt) &&
            std::isfinite(station.lat) && std::isfinite(station.lon)) {
            js << std::fixed << std::setprecision(1)
               << elevation_deg(station.lat, station.lon, station.alt,
                                 it.last_lat, it.last_lon, it.last_alt);
        } else {
            js << "null";
        }
        js << ",\"first_time\":\"" << json_escape(it.first_time) << "\"";
        js << ",\"last_time\":\"" << json_escape(format_sonde_time(it.last_time_raw, item.modified)) << "\"";
        js << ",\"modified\":" << static_cast<long long>(item.modified);
        js << ",\"launchsite\":";
        if (std::isfinite(it.last_lat) && std::isfinite(it.last_lon)) {
            auto site = getLaunchsiteCached(item.serial);
            if (site && !site->empty()) js << "\"" << json_escape(*site) << "\""; else js << "null";
        } else {
            js << "null";
        }
        if (include_track) {
            js << ",\"track\":[" << it.track_json << "]";
            js << ",\"prediction\":" << prediction_json_for_serial(app, item.serial);
        }
        js << "}";
    }
    js << "]}";
    return js.str();
}

struct OzoneXdata {
    int instrument_type = 0;
    int instrument_number = 0;
    double pump_temperature_c = 0.0;
    double ozone_current_ua = 0.0;
    double battery_voltage_v = 0.0;
    int pump_current_ma = 0;
    double external_voltage_v = 0.0;
};

static std::optional<OzoneXdata> decodeOzoneXdata(const std::string &aux_raw) {
    std::string x;
    x.reserve(aux_raw.size());
    for (unsigned char c : aux_raw) x.push_back(static_cast<char>(std::toupper(c)));
    while (!x.empty() && std::isspace(static_cast<unsigned char>(x.front()))) x.erase(x.begin());
    while (!x.empty() && std::isspace(static_cast<unsigned char>(x.back()))) x.pop_back();

    if (x.size() != 20) return std::nullopt;
    for (unsigned char c : x) {
        if (!std::isxdigit(c)) return std::nullopt;
    }

    auto hexAt = [&](size_t pos, size_t len) -> long {
        return std::strtol(x.substr(pos, len).c_str(), nullptr, 16);
    };

    OzoneXdata d;
    d.instrument_type = static_cast<int>(hexAt(0, 2));
    if (d.instrument_type != 5) return std::nullopt;

    d.instrument_number = static_cast<int>(hexAt(2, 2));
    d.pump_temperature_c = hexAt(4, 4) / 100.0;
    d.ozone_current_ua = hexAt(8, 5) / 10000.0;
    d.battery_voltage_v = hexAt(13, 2) / 10.0;
    d.pump_current_ma = static_cast<int>(hexAt(15, 3));
    d.external_voltage_v = hexAt(18, 2) / 10.0;
    return d;
}

static std::string radiosonde_detail_json(const App &app, const std::string &serial_raw) {
    namespace fs = std::filesystem;
    const std::string serial = sanitize_serial(serial_raw);
    const fs::path path = fs::path(app.sondes_dir) / (serial + ".json");

    std::error_code ec;
    if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
        return "{\"error\":\"no log found for serial " + json_escape(serial) + "\"}";
    }

    std::map<std::string, std::string> str_fields;
    std::map<std::string, double> num_fields;
    static const std::vector<std::string> string_keys = {
        "type", "subtype", "id", "serial", "datetime", "time", "aux", "ref_datetime", "ref_position",
        "rs41_mainboard", "rs41_mainboard_serial", "rs41_pressure_serial"
    };
    static const std::vector<std::string> number_keys = {
        "frame", "lat", "lon", "alt", "altitude", "vel_h", "heading", "vel_v", "sats", "sat",
        "bt", "batt", "temp", "humidity", "pressure", "burstkilltimer", "killtimer",
        "wsrx_frequency", "rs41_mainboard_fw", "tx_power_raw", "cpu_temp", "batt_capacity",
        "radio_temp", "launch_alt", "flightmode_height", "power_level", "sw_resets",
        "ubx_discarded", "ubx_missing", "sonde_status",
        "status_0B", "ref_temp", "error_log", "heating_pwm", "batt_capacity_fresh", "batt_capacity_low"
    };
    bool encrypted = false;
    bool saw_encrypted = false;
    std::string best_subtype;
    bool best_subtype_specific = false;

    double first_alt = std::numeric_limits<double>::quiet_NaN();
    double first_lat = std::numeric_limits<double>::quiet_NaN();
    std::string first_time;
    long frames = 0;
    bool first_valid = true;

    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.find('{') == std::string::npos) continue;
        frames++;

        for (const auto &k : string_keys) {
            if (auto v = extract_json_string(line, k)) str_fields[k] = *v;
        }
        if (auto st = extract_json_string(line, "subtype"); st && looksLikeSondeSubtypeName(*st)) {
            const bool generic = isGenericSubtype(*st, line);
            if (!generic || !best_subtype_specific) {
                best_subtype = *st;
                if (!generic) best_subtype_specific = true;
            }
        }
        for (const auto &k : number_keys) {
            if (auto v = extract_json_number(line, k)) num_fields[k] = *v;
        }
        if (line.find("\"encrypted\"") != std::string::npos) {
            saw_encrypted = true;
            encrypted = line.find("\"encrypted\": true") != std::string::npos ||
                        line.find("\"encrypted\":true") != std::string::npos;
        }

        auto alt = extract_json_number(line, "alt");
        if (!alt) alt = extract_json_number(line, "altitude");
        auto dt = extract_json_string(line, "datetime");
        if (!dt) dt = extract_json_string(line, "time");
        if (first_valid) {
            if (alt) first_alt = *alt;
            if (dt) first_time = *dt;
            first_valid = false;
        }
        if (!std::isfinite(first_lat)) {
            if (auto la = extract_json_number(line, "lat"); la && *la != 0.0) first_lat = *la;
        }
    }

    if (frames == 0) {
        return "{\"error\":\"no valid frames found for serial " + json_escape(serial) + "\"}";
    }

    std::time_t modified = 0;
    auto ftime = fs::last_write_time(path, ec);
    if (!ec) {
        auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
        modified = std::chrono::system_clock::to_time_t(sctp);
    }

    std::string display_type = !best_subtype.empty() ? best_subtype
                              : (str_fields.count("type") ? str_fields["type"] : "");
    std::string display_serial = str_fields.count("id") ? str_fields["id"]
                                : (str_fields.count("serial") ? str_fields["serial"] : serial);

    std::ostringstream js;
    js << "{";
    js << "\"serial\":\"" << json_escape(display_serial) << "\"";
    js << ",\"type\":\"" << json_escape(display_type) << "\"";
    js << ",\"frames\":" << frames;
    js << ",\"modified\":" << static_cast<long long>(modified);
    js << ",\"first_time\":\"" << json_escape(first_time) << "\"";
    js << ",\"first_altitude\":";
    if (std::isfinite(first_alt)) js << std::fixed << std::setprecision(1) << first_alt; else js << "null";
    js << ",\"first_latitude\":";
    if (std::isfinite(first_lat)) js << std::fixed << std::setprecision(6) << first_lat; else js << "null";
    if (saw_encrypted) js << ",\"encrypted\":" << (encrypted ? "true" : "false");

    for (const auto &k : string_keys) {
        if (k == "type" || k == "subtype" || k == "id" || k == "serial") continue;
        auto it = str_fields.find(k);
        js << ",\"" << k << "\":";
        if (it != str_fields.end()) js << "\"" << json_escape(it->second) << "\""; else js << "null";
    }
    for (const auto &k : number_keys) {
        auto it = num_fields.find(k);
        js << ",\"" << k << "\":";
        if (it != num_fields.end()) js << std::fixed << std::setprecision(6) << it->second << std::defaultfloat;
        else js << "null";
    }

    {
        auto aux_it = str_fields.find("aux");
        std::optional<OzoneXdata> ozone = (aux_it != str_fields.end())
            ? decodeOzoneXdata(aux_it->second) : std::nullopt;
        if (ozone) {
            js << ",\"o3_instrument_number\":" << ozone->instrument_number;
            js << ",\"o3_pump_temperature_c\":" << std::fixed << std::setprecision(2)
               << ozone->pump_temperature_c << std::defaultfloat;
            js << ",\"o3_current_ua\":" << std::fixed << std::setprecision(4)
               << ozone->ozone_current_ua << std::defaultfloat;
            js << ",\"o3_battery_v\":" << std::fixed << std::setprecision(1)
               << ozone->battery_voltage_v << std::defaultfloat;
            js << ",\"o3_pump_current_ma\":" << ozone->pump_current_ma;
            js << ",\"o3_external_v\":" << std::fixed << std::setprecision(1)
               << ozone->external_voltage_v << std::defaultfloat;
        }
    }

    const StationPos station = current_station(app);
    if (num_fields.count("lat") && num_fields.count("lon") &&
        std::isfinite(station.lat) && std::isfinite(station.lon)) {
        js << ",\"distance_km\":" << std::fixed << std::setprecision(1)
           << haversine_km(station.lat, station.lon, num_fields["lat"], num_fields["lon"]);
        js << ",\"bearing_deg\":" << std::fixed << std::setprecision(0)
           << bearing_deg(station.lat, station.lon, num_fields["lat"], num_fields["lon"]);

        double target_alt = num_fields.count("alt") ? num_fields["alt"]
                           : (num_fields.count("altitude") ? num_fields["altitude"]
                           : std::numeric_limits<double>::quiet_NaN());
        if (std::isfinite(target_alt)) {
            js << ",\"elevation_deg\":" << std::fixed << std::setprecision(1)
               << elevation_deg(station.lat, station.lon, station.alt,
                                 num_fields["lat"], num_fields["lon"], target_alt);
        } else {
            js << ",\"elevation_deg\":null";
        }
    } else {
        js << ",\"distance_km\":null";
        js << ",\"bearing_deg\":null";
        js << ",\"elevation_deg\":null";
    }

    js << "}";
    return js.str();
}

static const size_t kMaxRequestBytes = 4 * 1024 * 1024;

static bool read_full_request(int fd, std::string &out) {
    char buf[8192];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return false;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > kMaxRequestBytes) return false;
        header_end = out.find("\r\n\r\n");
    }

    long long content_length = 0;
    std::string cl = get_header(out, "Content-Length");
    if (!cl.empty()) {
        try { content_length = std::stoll(cl); } catch (...) { content_length = 0; }
    }
    if (content_length < 0) content_length = 0;
    if (static_cast<size_t>(content_length) > kMaxRequestBytes) return false;

    size_t body_start = header_end + 4;
    while (out.size() - body_start < static_cast<size_t>(content_length)) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > kMaxRequestBytes) return false;
    }
    return true;
}

static std::string request_body(const std::string &request) {
    size_t pos = request.find("\r\n\r\n");
    if (pos == std::string::npos) return "";
    std::string body = request.substr(pos + 4);
    std::string cl = get_header(request, "Content-Length");
    if (!cl.empty()) {
        try {
            size_t len = static_cast<size_t>(std::stoll(cl));
            if (len <= body.size()) body.resize(len);
        } catch (...) {}
    }
    return body;
}

struct WfRadio {
    std::string name;
    std::string radio;
    double min_mhz = 0.0;
    double max_mhz = 0.0;
};

struct WfSettings {
    bool enabled = true;
    std::vector<WfRadio> radios;
    int bin_hz = 1000;
    double interval_sec = 0.2;
    int max_bins = 8192;
    double min_peak_hz = 1500.0;
};

static std::string ini_section_value(const std::string &ini_text, const std::string &section, const std::string &key) {
    std::istringstream in(ini_text);
    std::string line;
    std::string current;
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string();
        size_t b = s.find_last_not_of(" \t\r\n");
        return s.substr(a, b - a + 1);
    };
    while (std::getline(in, line)) {
        size_t comment = line.find_first_of("#;");
        if (comment != std::string::npos) line = line.substr(0, comment);
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            current = trim(line.substr(1, line.size() - 2));
            std::transform(current.begin(), current.end(), current.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            continue;
        }
        if (current != section) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        if (trim(line.substr(0, eq)) != key) continue;
        return trim(line.substr(eq + 1));
    }
    return "";
}

static double wf_to_double(const std::string &s, double fallback) {
    if (s.empty()) return fallback;
    try { return std::stod(s); } catch (...) { return fallback; }
}

static bool wf_to_bool(const std::string &s, bool fallback) {
    if (s.empty()) return fallback;
    std::string v = s;
    std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (v == "1" || v == "true" || v == "yes" || v == "on") return true;
    if (v == "0" || v == "false" || v == "no" || v == "off") return false;
    return fallback;
}

static WfSettings load_waterfall_settings(const App &app) {
    WfSettings ws;
    const std::string ini = read_file(app.config_file, 256 * 1024);
    ws.enabled = wf_to_bool(ini_section_value(ini, "waterfall", "enabled"), true);
    const int scan_bin = static_cast<int>(wf_to_double(ini_section_value(ini, "scan", "power_bin_hz"), 1000.0));
    ws.bin_hz = static_cast<int>(wf_to_double(ini_section_value(ini, "waterfall", "bin_hz"), scan_bin));
    ws.bin_hz = std::max(100, std::min(50000, ws.bin_hz));
    const double interval_ms = wf_to_double(ini_section_value(ini, "waterfall", "interval_ms"), 200.0);
    ws.interval_sec = std::max(0.1, std::min(5.0, interval_ms / 1000.0));
    ws.min_peak_hz = std::max(0.0, std::min(50000.0, wf_to_double(ini_section_value(ini, "waterfall", "min_peak_hz"), 1500.0)));
    ws.max_bins = static_cast<int>(std::max(256.0, std::min(16384.0, wf_to_double(ini_section_value(ini, "waterfall", "max_bins"), 8192.0))));
    const double scan_min = wf_to_double(ini_section_value(ini, "scan", "min_mhz"), 400.0);
    const double scan_max = wf_to_double(ini_section_value(ini, "scan", "max_mhz"), 406.0);
    for (int i = 1; i <= 16; ++i) {
        const std::string sec = "radio" + std::to_string(i);
        const std::string radio = ini_section_value(ini, sec, "radio_name");
        if (radio.empty()) continue;
        WfRadio r;
        r.name = ini_section_value(ini, sec, "name");
        if (r.name.empty()) r.name = sec;
        r.radio = radio;
        r.min_mhz = wf_to_double(ini_section_value(ini, sec, "min_mhz"), scan_min);
        r.max_mhz = wf_to_double(ini_section_value(ini, sec, "max_mhz"), scan_max);
        if (r.max_mhz > r.min_mhz && r.min_mhz > 0.0) ws.radios.push_back(r);
    }
    if (ws.radios.empty()) {
        WfRadio r;
        r.name = "default";
        r.radio = ini_section_value(ini, "ka9q", "radio_name");
        if (r.radio.empty()) r.radio = "wettersonde.local";
        r.min_mhz = scan_min;
        r.max_mhz = scan_max;
        if (r.max_mhz > r.min_mhz && r.min_mhz > 0.0) ws.radios.push_back(r);
    }
    std::sort(ws.radios.begin(), ws.radios.end(), [](const WfRadio &a, const WfRadio &b) { return a.min_mhz < b.min_mhz; });
    return ws;
}

struct WfRow {
    double start_hz = 0.0;
    double stop_hz = 0.0;
    std::vector<float> db;
    bool valid = false;
};

struct WfProc {
    pid_t pid = -1;
    int fd = -1;
    std::string buf;
    WfRow row;
    std::chrono::steady_clock::time_point started;
    std::chrono::steady_clock::time_point last_line;
};

static std::mutex g_wf_mutex;
static std::condition_variable g_wf_cv;
static int g_wf_clients = 0;
static bool g_wf_running = false;
static uint64_t g_wf_seq = 0;
static std::string g_wf_frame;
static uint64_t g_wf_status_seq = 0;
static std::string g_wf_status;
static std::chrono::steady_clock::time_point g_wf_last_client = std::chrono::steady_clock::now();

static void wf_set_status(const std::string &json) {
    std::lock_guard<std::mutex> lock(g_wf_mutex);
    if (json == g_wf_status) return;
    g_wf_status = json;
    ++g_wf_status_seq;
    g_wf_cv.notify_all();
}

static std::string wf_base64(const std::vector<uint8_t> &in) {
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (static_cast<uint32_t>(in[i]) << 16) | (static_cast<uint32_t>(in[i + 1]) << 8) | in[i + 2];
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(tbl[(v >> 6) & 63]);
        out.push_back(tbl[v & 63]);
    }
    if (i < in.size()) {
        uint32_t v = static_cast<uint32_t>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<uint32_t>(in[i + 1]) << 8;
        out.push_back(tbl[(v >> 18) & 63]);
        out.push_back(tbl[(v >> 12) & 63]);
        out.push_back(i + 1 < in.size() ? tbl[(v >> 6) & 63] : '=');
        out.push_back('=');
    }
    return out;
}

static bool wf_parse_line(const std::string &line, WfRow &row) {
    std::vector<std::string> f;
    size_t pos = 0;
    while (pos <= line.size()) {
        size_t c = line.find(',', pos);
        if (c == std::string::npos) c = line.size();
        f.push_back(line.substr(pos, c - pos));
        pos = c + 1;
    }
    if (f.size() < 7) return false;
    try {
        const double start_hz = std::stod(f[1]);
        const double stop_hz = std::stod(f[2]);
        const long n = std::stol(f[4]);
        if (n <= 1 || stop_hz <= start_hz) return false;
        std::vector<float> db;
        db.reserve(f.size() - 5);
        for (size_t i = 5; i < f.size(); ++i) {
            const double v = std::stod(f[i]);
            db.push_back(std::isfinite(v) ? static_cast<float>(v) : -200.0f);
        }
        if (db.size() < 2) return false;
        row.start_hz = start_hz;
        row.stop_hz = stop_hz;
        row.db.swap(db);
        row.valid = true;
        return true;
    } catch (...) {
        return false;
    }
}

static std::vector<float> wf_remove_narrow(const std::vector<float> &db, double bin_hz, double min_width_hz) {
    const size_t n = db.size();
    if (n < 3 || !(bin_hz > 0.0) || !(min_width_hz > 0.0)) return db;
    const long k = std::lround(min_width_hz / bin_hz);
    if (k < 2) return db;
    const long a = (k - 1) / 2;
    const long b = k - 1 - a;
    std::vector<float> eroded(n);
    for (long i = 0; i < static_cast<long>(n); ++i) {
        float m = db[static_cast<size_t>(i)];
        for (long j = std::max(0L, i - a); j <= std::min(static_cast<long>(n) - 1, i + b); ++j) m = std::min(m, db[static_cast<size_t>(j)]);
        eroded[static_cast<size_t>(i)] = m;
    }
    std::vector<float> out(n);
    for (long i = 0; i < static_cast<long>(n); ++i) {
        float m = eroded[static_cast<size_t>(i)];
        for (long j = std::max(0L, i - b); j <= std::min(static_cast<long>(n) - 1, i + a); ++j) m = std::max(m, eroded[static_cast<size_t>(j)]);
        out[static_cast<size_t>(i)] = std::min(db[static_cast<size_t>(i)], m);
    }
    return out;
}

static std::string wf_build_frame(const std::vector<WfProc> &procs, int max_bins, double min_peak_hz, uint64_t seq) {
    double f0 = 0.0, f1 = 0.0;
    size_t total = 0;
    bool any = false;
    for (const auto &p : procs) {
        if (!p.row.valid) continue;
        if (!any) { f0 = p.row.start_hz; f1 = p.row.stop_hz; any = true; }
        f0 = std::min(f0, p.row.start_hz);
        f1 = std::max(f1, p.row.stop_hz);
        total += p.row.db.size();
    }
    if (!any || f1 <= f0) return "";
    const size_t n = std::max<size_t>(2, std::min<size_t>(static_cast<size_t>(max_bins), total));
    std::vector<float> out(n, -1000.0f);
    for (const auto &p : procs) {
        if (!p.row.valid) continue;
        const size_t m = p.row.db.size();
        const std::vector<float> clean = wf_remove_narrow(p.row.db, (p.row.stop_hz - p.row.start_hz) / static_cast<double>(m - 1), min_peak_hz);
        for (size_t i = 0; i < m; ++i) {
            const double f = p.row.start_hz + (p.row.stop_hz - p.row.start_hz) * static_cast<double>(i) / static_cast<double>(m - 1);
            long k = std::lround((f - f0) / (f1 - f0) * static_cast<double>(n - 1));
            if (k < 0 || k >= static_cast<long>(n)) continue;
            if (clean[i] > out[static_cast<size_t>(k)]) out[static_cast<size_t>(k)] = clean[i];
        }
    }
    float lo = 1e9f;
    for (size_t i = 0; i < n; ++i) {
        if (out[i] <= -999.0f) {
            if (i > 0) out[i] = out[i - 1];
        } else if (out[i] < lo) {
            lo = out[i];
        }
    }
    if (out[0] <= -999.0f) {
        for (size_t i = 1; i < n; ++i) if (out[i] > -999.0f) { for (size_t j = 0; j < i; ++j) out[j] = out[i]; break; }
    }
    if (lo > 1e8f) return "";
    const double base = std::floor(lo) - 1.0;
    std::vector<uint8_t> q(n);
    for (size_t i = 0; i < n; ++i) {
        const double v = std::round((out[i] - base) * 2.0);
        q[i] = static_cast<uint8_t>(std::max(0.0, std::min(255.0, v)));
    }
    std::ostringstream js;
    js << std::fixed << std::setprecision(6)
       << "{\"seq\":" << seq
       << ",\"f0\":" << f0 / 1e6
       << ",\"f1\":" << f1 / 1e6
       << std::setprecision(1)
       << ",\"base\":" << base
       << ",\"step\":0.5,\"n\":" << n
       << ",\"d\":\"" << wf_base64(q) << "\"}";
    return js.str();
}

static bool wf_spawn(const WfSettings &ws, const WfRadio &r, WfProc &p) {
    const double start_hz = std::round(r.min_mhz * 1e6);
    const double stop_hz = std::round(r.max_mhz * 1e6);
    const double center_hz = (start_hz + stop_hz) / 2.0;
    long bins = static_cast<long>(std::floor((stop_hz - start_hz) / ws.bin_hz)) + 1;
    if (bins < 8) bins = 8;
    const std::string ssrc = std::to_string(std::llround(center_hz / 1000.0)) + "23";
    const std::string center = std::to_string(std::llround(center_hz));
    const std::string bin_hz = std::to_string(ws.bin_hz);
    const std::string nbins = std::to_string(bins);
    std::ostringstream iv;
    iv << std::setprecision(3) << ws.interval_sec;
    const std::string interval = iv.str();

    int pipefd[2];
    if (pipe(pipefd) != 0) return false;
    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        setpgid(0, 0);
        dup2(pipefd[1], STDOUT_FILENO);
        const int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
        }
        for (int fd = 3; fd < 1024; ++fd) close(fd);
        const char *args_stdbuf[] = {"stdbuf", "-oL", "powers", r.radio.c_str(), "-f", center.c_str(), "-w", bin_hz.c_str(),
                                     "-b", nbins.c_str(), "-i", interval.c_str(), "-c", "2000000000", "-s", ssrc.c_str(), nullptr};
        execvp("stdbuf", const_cast<char *const *>(args_stdbuf));
        execvp("powers", const_cast<char *const *>(args_stdbuf + 2));
        _exit(127);
    }
    setpgid(pid, pid);
    close(pipefd[1]);
    fcntl(pipefd[0], F_SETFL, fcntl(pipefd[0], F_GETFL) | O_NONBLOCK);
    fcntl(pipefd[0], F_SETFD, FD_CLOEXEC);
    p.pid = pid;
    p.fd = pipefd[0];
    p.buf.clear();
    p.row = WfRow{};
    p.started = std::chrono::steady_clock::now();
    p.last_line = p.started;
    return true;
}

static void wf_kill(WfProc &p) {
    if (p.fd >= 0) { close(p.fd); p.fd = -1; }
    if (p.pid > 0) {
        kill(-p.pid, SIGTERM);
        kill(p.pid, SIGTERM);
        for (int i = 0; i < 20; ++i) {
            if (waitpid(p.pid, nullptr, WNOHANG) != 0) { p.pid = -1; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (p.pid > 0) {
            kill(-p.pid, SIGKILL);
            kill(p.pid, SIGKILL);
            waitpid(p.pid, nullptr, 0);
            p.pid = -1;
        }
    }
}

static std::string wf_signature(const WfSettings &ws) {
    std::ostringstream sig;
    sig << ws.enabled << '|' << ws.bin_hz << '|' << ws.interval_sec << '|' << ws.min_peak_hz << '|' << ws.max_bins;
    for (const auto &r : ws.radios) sig << '|' << r.radio << ',' << r.min_mhz << ',' << r.max_mhz;
    return sig.str();
}

static void wf_announce(const WfSettings &ws) {
    if (!ws.enabled) {
        wf_set_status("{\"disabled\":true}");
    } else if (ws.radios.empty()) {
        wf_set_status("{\"error\":\"no radio configured\"}");
    } else {
        wf_set_status("{\"state\":\"starting\"}");
    }
}

static void waterfall_thread(App app) {
    WfSettings ws = load_waterfall_settings(app);
    std::string ws_sig = wf_signature(ws);
    std::vector<WfProc> procs(ws.radios.size());
    std::vector<std::chrono::steady_clock::time_point> restart_at(ws.radios.size(), std::chrono::steady_clock::now());
    auto stall_for = [](const WfSettings &w) {
        return std::chrono::milliseconds(static_cast<int>(std::max(10.0, w.interval_sec * 20.0) * 1000.0));
    };
    auto stall = stall_for(ws);
    bool reported_wait = false;
    struct stat cfg_st{};
    struct timespec cfg_mtime{};
    if (stat(app.config_file.c_str(), &cfg_st) == 0) cfg_mtime = cfg_st.st_mtim;
    auto next_cfg_check = std::chrono::steady_clock::now() + std::chrono::seconds(2);

    wf_announce(ws);

    while (!g_stop) {
        if (std::chrono::steady_clock::now() >= next_cfg_check) {
            next_cfg_check = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            if (stat(app.config_file.c_str(), &cfg_st) == 0 &&
                (cfg_st.st_mtim.tv_sec != cfg_mtime.tv_sec || cfg_st.st_mtim.tv_nsec != cfg_mtime.tv_nsec)) {
                cfg_mtime = cfg_st.st_mtim;
                WfSettings fresh = load_waterfall_settings(app);
                const std::string fresh_sig = wf_signature(fresh);
                if (fresh_sig != ws_sig) {
                    for (auto &p : procs) wf_kill(p);
                    ws = fresh;
                    ws_sig = fresh_sig;
                    procs.assign(ws.radios.size(), WfProc{});
                    restart_at.assign(ws.radios.size(), std::chrono::steady_clock::now() + std::chrono::seconds(1));
                    stall = stall_for(ws);
                    reported_wait = false;
                    {
                        std::lock_guard<std::mutex> lock(g_wf_mutex);
                        g_wf_frame.clear();
                    }
                    wf_announce(ws);
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_wf_mutex);
            if (g_wf_clients == 0 && std::chrono::steady_clock::now() - g_wf_last_client > std::chrono::seconds(10)) {
                g_wf_running = false;
                break;
            }
        }
        if (!ws.enabled || ws.radios.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            continue;
        }

        const auto now = std::chrono::steady_clock::now();
        for (size_t i = 0; i < procs.size(); ++i) {
            if (procs[i].pid <= 0 && now >= restart_at[i]) {
                if (!wf_spawn(ws, ws.radios[i], procs[i])) restart_at[i] = now + std::chrono::seconds(3);
            }
        }

        std::vector<pollfd> pfds;
        std::vector<size_t> idx;
        for (size_t i = 0; i < procs.size(); ++i) {
            if (procs[i].fd < 0) continue;
            pfds.push_back({procs[i].fd, POLLIN, 0});
            idx.push_back(i);
        }
        if (pfds.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        const int pr = poll(pfds.data(), pfds.size(), 500);
        if (pr < 0 && errno != EINTR) break;

        bool emit = false;
        for (size_t k = 0; k < pfds.size(); ++k) {
            WfProc &p = procs[idx[k]];
            if (!(pfds[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char chunk[65536];
            bool eof = false;
            while (true) {
                const ssize_t r = read(p.fd, chunk, sizeof(chunk));
                if (r > 0) { p.buf.append(chunk, static_cast<size_t>(r)); continue; }
                if (r == 0) eof = true;
                break;
            }
            size_t nl;
            while ((nl = p.buf.find('\n')) != std::string::npos) {
                std::string line = p.buf.substr(0, nl);
                p.buf.erase(0, nl + 1);
                if (wf_parse_line(line, p.row)) {
                    p.last_line = std::chrono::steady_clock::now();
                    if (idx[k] == 0 || !procs[0].row.valid || procs[0].pid <= 0) emit = true;
                }
            }
            if (p.buf.size() > 4 * 1024 * 1024) p.buf.clear();
            if (eof) {
                wf_kill(p);
                restart_at[idx[k]] = std::chrono::steady_clock::now() + std::chrono::seconds(3);
                wf_set_status("{\"error\":\"powers stopped (" + json_escape(ws.radios[idx[k]].radio) + "), restarting\"}");
                reported_wait = false;
            }
        }

        const auto after = std::chrono::steady_clock::now();
        for (size_t i = 0; i < procs.size(); ++i) {
            if (procs[i].pid > 0 && after - procs[i].last_line > stall) {
                wf_kill(procs[i]);
                restart_at[i] = after + std::chrono::seconds(2);
                wf_set_status("{\"error\":\"no data from " + json_escape(ws.radios[i].radio) + ", restarting powers\"}");
                reported_wait = false;
            }
        }

        if (emit) {
            std::lock_guard<std::mutex> lock(g_wf_mutex);
            const std::string frame = wf_build_frame(procs, ws.max_bins, ws.min_peak_hz, g_wf_seq + 1);
            if (!frame.empty()) {
                g_wf_frame = frame;
                ++g_wf_seq;
                if (!reported_wait) {
                    const std::string st = "{\"state\":\"live\"}";
                    if (g_wf_status != st) { g_wf_status = st; ++g_wf_status_seq; }
                    reported_wait = true;
                }
                g_wf_cv.notify_all();
            }
        }
    }

    for (auto &p : procs) wf_kill(p);
}

static bool send_all(int fd, const std::string &data) {
    size_t off = 0;
    while (off < data.size()) {
        const ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
        if (n > 0) { off += static_cast<size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static void serve_waterfall(int fd, const App &app) {
    std::ostringstream h;
    h << "HTTP/1.1 200 OK\r\n"
      << "Date: " << http_date() << "\r\n"
      << "Server: wsrx-web\r\n"
      << "Content-Type: text/event-stream; charset=utf-8\r\n"
      << "Cache-Control: no-store\r\n"
      << "X-Accel-Buffering: no\r\n"
      << "Connection: close\r\n\r\n"
      << "retry: 3000\n\n";
    timeval tv{};
    tv.tv_sec = 10;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (!send_all(fd, h.str())) return;

    {
        std::lock_guard<std::mutex> lock(g_wf_mutex);
        ++g_wf_clients;
        g_wf_last_client = std::chrono::steady_clock::now();
        if (!g_wf_running) {
            g_wf_running = true;
            g_wf_status.clear();
            g_wf_frame.clear();
            std::thread(waterfall_thread, app).detach();
        }
    }

    uint64_t seen_frame = 0;
    uint64_t seen_status = 0;
    while (!g_stop) {
        std::string out;
        {
            std::unique_lock<std::mutex> lock(g_wf_mutex);
            g_wf_cv.wait_for(lock, std::chrono::seconds(15), [&] {
                return g_stop || (g_wf_seq != seen_frame && !g_wf_frame.empty()) ||
                       (g_wf_status_seq != seen_status && !g_wf_status.empty());
            });
            if (g_wf_status_seq != seen_status && !g_wf_status.empty()) {
                seen_status = g_wf_status_seq;
                out += "event: status\ndata: " + g_wf_status + "\n\n";
            }
            if (g_wf_seq != seen_frame && !g_wf_frame.empty()) {
                seen_frame = g_wf_seq;
                out += "data: " + g_wf_frame + "\n\n";
            }
        }
        if (out.empty()) out = ": ping\n\n";
        if (!send_all(fd, out)) break;
    }

    std::lock_guard<std::mutex> lock(g_wf_mutex);
    --g_wf_clients;
    g_wf_last_client = std::chrono::steady_clock::now();
}

static void handle_client(int fd, const App &app) {
    std::string request_str;
    if (!read_full_request(fd, request_str)) { close(fd); return; }

    if (!check_auth(app, request_str)) {
        send_unauthorized(fd);
        close(fd);
        return;
    }

    std::istringstream req(request_str);
    std::string method, target, version;
    req >> method >> target >> version;
    std::string path = target;
    std::string query;
    size_t qpos = target.find('?');
    if (qpos != std::string::npos) {
        path = target.substr(0, qpos);
        query = target.substr(qpos + 1);
    }

    if (path == "/api/waterfall") {
        serve_waterfall(fd, app);
        close(fd);
        return;
    }

    if (path.rfind("/api/", 0) != 0 && method == "GET") {
        if (send_static_file(fd, app, path)) { close(fd); return; }
    }

    if (path == "/api/status") {
        int rc = 0;
        std::string raw;
        cached_script_status(app, raw, rc);
        bool running = rc == 0;
        std::string pid;
        std::string pidfile = app.base_dir + "/pidfiles/wsrx.pid";
        if (file_exists(pidfile)) pid = read_file(pidfile, 64);
        pid.erase(std::remove(pid.begin(), pid.end(), '\n'), pid.end());
        std::ostringstream js;
        js << "{\"running\":" << (running ? "true" : "false")
           << ",\"pid\":\"" << json_escape(pid) << "\""
           << ",\"base_dir\":\"" << json_escape(app.base_dir) << "\""
           << ",\"web_dir\":\"" << json_escape(app.web_dir) << "\""
           << ",\"raw\":\"" << json_escape(raw) << "\""
           << ",\"channels\":" << active_channels_json(app)
           << ",\"channel_details\":" << active_channels_json(app, true) << "}";
        send_response(fd, 200, "application/json", js.str());
    } else if (path == "/api/log") {
        int lines = 300;
        auto qm = parse_query(query);
        if (qm.count("lines")) lines = std::max(1, std::min(2000, atoi(qm["lines"].c_str())));
        send_response(fd, 200, "text/plain", tail_lines(read_file(app.log_file, 1024 * 1024), lines));
    } else if (path == "/api/config") {
        if (method == "POST") {
            std::string body = request_body(request_str);
            if (body.size() > 512 * 1024) {
                send_response(fd, 413, "text/plain", "config.ini too large (max 512 KB)\n");
            } else if (write_file_atomic(app.config_file, body)) {
                send_response(fd, 200, "text/plain", "OK\n");
            } else {
                send_response(fd, 500, "text/plain", "failed to write config.ini\n");
            }
        } else {
            send_response(fd, 200, "text/plain", read_file(app.config_file, 256 * 1024));
        }
    } else if (path == "/api/whitelist") {
        if (method == "POST") {
            std::string body = request_body(request_str);
            if (body.size() > 512 * 1024) {
                send_response(fd, 413, "text/plain", "whitelist too large (max 512 KB)\n");
            } else if (write_file_atomic(app.whitelist_file, body)) {
                send_response(fd, 200, "text/plain", "OK\n");
            } else {
                send_response(fd, 500, "text/plain", "failed to write whitelist\n");
            }
        } else {
            send_response(fd, 200, "text/plain", read_file(app.whitelist_file, 256 * 1024));
        }
    } else if (path == "/api/blacklist") {
        if (method == "POST") {
            std::string body = request_body(request_str);
            if (body.size() > 512 * 1024) {
                send_response(fd, 413, "text/plain", "blacklist too large (max 512 KB)\n");
            } else if (write_file_atomic(app.blacklist_file, body)) {
                send_response(fd, 200, "text/plain", "OK\n");
            } else {
                send_response(fd, 500, "text/plain", "failed to write blacklist\n");
            }
        } else {
            send_response(fd, 200, "text/plain", read_file(app.blacklist_file, 256 * 1024));
        }
    } else if (path == "/api/spectrum") {
        request_live_spectrum(app);
        std::string t = read_file(app.spectrum_file, 2 * 1024 * 1024);
        if (t.empty() && !file_exists(app.spectrum_file)) {
            std::string legacy = app.base_dir + "/data/scan_spectrum.json";
            t = read_file(legacy, 2 * 1024 * 1024);
        }
        if (t.empty()) {
            t = "{\"error\":\"spectrum_live.json not found yet\",\"points\":[]}";
        }
        send_response(fd, 200, "application/json", t);
    } else if (path == "/api/peaks") {
        std::string t = read_file(app.peaks_file, 512 * 1024);
        if (t.empty()) {
            std::string legacy = app.base_dir + "/data/scan_spectrum.json";
            t = read_file(legacy, 512 * 1024);
        }
        if (t.empty()) {
            t = "{\"error\":\"scan_peaks.json not found yet\",\"peaks\":[]}";
        }
        send_response(fd, 200, "application/json", t);
    } else if (path == "/api/cpu") {
        std::string t = read_file(app.cpu_file, 4096);
        if (t.empty()) {
            t = "{\"error\":\"cpu_load.json not found yet\",\"cpu_percent\":null}";
        }
        send_response(fd, 200, "application/json", t);
    } else if (path == "/api/version") {
        std::string t = read_file(app.version_file, 4096);
        if (t.empty()) {
            t = "{\"version\":null}";
        }
        send_response(fd, 200, "application/json", t);
    } else if (path == "/api/radiosondes") {
        auto qm = parse_query(query);
        long long max_age_sec = 0;
        if (qm.count("active_sec")) {
            try { max_age_sec = std::stoll(qm["active_sec"]); } catch (...) { max_age_sec = 0; }
        } else if (qm.count("hours")) {
            try { max_age_sec = static_cast<long long>(std::stod(qm["hours"]) * 3600.0); } catch (...) { max_age_sec = 0; }
        }
        bool include_track = qm.count("tracks") && qm["tracks"] != "0" && qm["tracks"] != "false";
        send_response(fd, 200, "application/json", radiosondes_json(app, max_age_sec, include_track));
    } else if (path == "/api/radiosonde") {
        auto qm = parse_query(query);
        std::string serial = qm.count("serial") ? qm["serial"] : "";
        if (serial.empty()) {
            send_response(fd, 400, "application/json", "{\"error\":\"missing serial parameter\"}");
        } else {
            send_response(fd, 200, "application/json", radiosonde_detail_json(app, serial));
        }
    } else if (path == "/api/clearlogs") {
        if (method != "POST") send_response(fd, 405, "text/plain", "POST required\n");
        else {
            int rc = 0;
            std::string out = run_cmd(shell_quote(app.script) + " clearlogs", &rc);
            send_response(fd, rc == 0 ? 200 : 500, "text/plain", out);
        }
    } else if (path == "/api/start" || path == "/api/stop" || path == "/api/restart") {
        if (method != "POST") send_response(fd, 405, "text/plain", "POST required\n");
        else {
            std::string action = path.substr(std::string("/api/").size());
            int rc = 0;

            std::string out = run_cmd(shell_quote(app.script) + " " + action + " wsrx", &rc);
            send_response(fd, rc == 0 ? 200 : 500, "text/plain", out);
        }
    } else if (path == "/api/update") {
        if (method != "POST") {
            send_response(fd, 405, "text/plain", "POST required\n");
        } else if (!file_exists(app.update_script)) {
            send_response(fd, 404, "text/plain", "update.sh not found in " + app.base_dir + "\n");
        } else if (g_update_running.exchange(true)) {
            send_response(fd, 409, "text/plain", "An update is already running.\n");
        } else {
            bool launched = run_detached_to_log(shell_quote(app.update_script), app.update_log);
            if (!launched) {
                g_update_running = false;
                send_response(fd, 500, "text/plain", "failed to start update.sh\n");
            } else {
                send_response(fd, 200, "text/plain",
                    "Update started in the background.\n"
                    "update.sh stops wsrx AND this web interface, pulls, rebuilds, then restarts both - "
                    "so this page will go quiet for a bit and then pick back up on its own once it's done. "
                    "No need to reload. This can take a few minutes.\n"
                    "If the rebuild fails, wsrx and the web interface stay stopped until you fix it "
                    "and run ./wsrx.sh start by hand.\n");
            }
        }
    } else if (path == "/api/updatelog") {
        int lines = 400;
        auto qm = parse_query(query);
        if (qm.count("lines")) lines = std::max(1, std::min(5000, atoi(qm["lines"].c_str())));
        std::string t = read_file(app.update_log, 1024 * 1024);
        if (t.empty() && !file_exists(app.update_log)) t = "No update has been run yet.\n";
        send_response(fd, 200, "text/plain", tail_lines(t, lines));
    } else {
        send_response(fd, 404, "text/plain", "not found\n");
    }
    close(fd);
}

int main(int argc, char **argv) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    App app;
    app.base_dir = get_exe_dir(argv[0]);
    int port = 8073;
    std::string bind_addr = "0.0.0.0";

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "-port" && i + 1 < argc) port = atoi(argv[++i]);
        else if (a == "-bind" && i + 1 < argc) bind_addr = argv[++i];
        else if (a == "-dir" && i + 1 < argc) app.base_dir = argv[++i];
        else if (a == "-h" || a == "-help") {
            std::cout << "Usage: wsrx-web [-bind 0.0.0.0] [-port 8073] [-dir /path/to/wsrx]\n";
            return 0;
        }
    }

    app.web_dir = app.base_dir + "/web";
    app.script = app.base_dir + "/wsrx.sh";
    app.log_file = app.base_dir + "/logs/wsrx.log";
    app.config_file = app.base_dir + "/config.ini";
    {
        std::string ini_text = read_file(app.config_file, 256 * 1024);
        app.whitelist_file = resolve_config_path(app.base_dir, ini_value(ini_text, "whitelist_file"), "whitelist.txt");
        app.blacklist_file = resolve_config_path(app.base_dir, ini_value(ini_text, "blacklist_file"), "blacklist.txt");
        app.web_auth_user = ini_value(ini_text, "web_auth_user");
        app.web_auth_pass = ini_value(ini_text, "web_auth_password");
    }
    app.spectrum_file = app.base_dir + "/data/spectrum_live.json";
    app.peaks_file = app.base_dir + "/data/scan_peaks.json";
    app.sondes_dir = app.base_dir + "/logs/sondes";
    app.cpu_file = app.base_dir + "/data/cpu_load.json";
    app.version_file = app.base_dir + "/data/version.json";
    app.update_script = app.base_dir + "/update.sh";
    app.update_log = app.base_dir + "/logs/update.log";

    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (inet_pton(AF_INET, bind_addr.c_str(), &addr.sin_addr) != 1) {
        std::cerr << "invalid bind address: " << bind_addr << "\n";
        return 1;
    }
    if (bind_addr == "0.0.0.0") addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(s, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
        perror("bind");
        return 1;
    }
    if (listen(s, 16) < 0) { perror("listen"); return 1; }

    std::cout << "wsrx-web listening on http://" << bind_addr << ":" << port << "\n";
    std::cout << "base_dir=" << app.base_dir << "\n";
    std::cout << "web_dir=" << app.web_dir << "\n";
    if (!app.web_auth_user.empty()) {
        std::cout << "web auth: enabled (user=" << app.web_auth_user << ")\n";
    } else {
        std::cout << "web auth: disabled (set web_auth_user/web_auth_password in config.ini [web] section to enable)\n";
    }

    std::thread(cpu_monitor_thread, app).detach();
    std::thread(prediction_scheduler_thread, app).detach();

    while (!g_stop) {
        sockaddr_in caddr{};
        socklen_t clen = sizeof(caddr);
        int c = accept(s, reinterpret_cast<sockaddr *>(&caddr), &clen);
        if (c < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        std::thread(handle_client, c, app).detach();
    }
    close(s);
    return 0;
}
