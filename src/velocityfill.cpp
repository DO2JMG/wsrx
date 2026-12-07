#include "velocityfill.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>

namespace {

struct LastFix {
    double t_day = 0.0;
    double lat = 0.0;
    double lon = 0.0;
    double alt = 0.0;
    std::chrono::steady_clock::time_point seen;
};

std::mutex g_mutex;
std::map<std::string, LastFix> g_last;
std::chrono::steady_clock::time_point g_last_prune;

bool secondsOfDay(const std::string& dt, double& out) {
    const auto tpos = dt.find('T');
    const std::string t = (tpos == std::string::npos) ? dt : dt.substr(tpos + 1);
    int h = 0, m = 0;
    double s = 0.0;
    if (std::sscanf(t.c_str(), "%d:%d:%lf", &h, &m, &s) != 3) return false;
    if (h < 0 || h > 23 || m < 0 || m > 59 || s < 0.0 || s >= 61.0) return false;
    out = h * 3600.0 + m * 60.0 + s;
    return true;
}

bool validPosition(const TelemetryFrame& f) {
    return std::isfinite(f.lat) && std::isfinite(f.lon) && std::isfinite(f.alt_m) &&
           !(f.lat == 0.0 && f.lon == 0.0) &&
           f.lat >= -90.0 && f.lat <= 90.0 && f.lon >= -180.0 && f.lon <= 180.0;
}

}

void fillMissingVelocity(TelemetryFrame& f) {
    if (f.serial.empty() || !validPosition(f)) return;
    double t_now = 0.0;
    if (!secondsOfDay(f.raw_datetime, t_now)) return;

    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(g_mutex);

    if (now - g_last_prune > std::chrono::minutes(10)) {
        for (auto it = g_last.begin(); it != g_last.end();) {
            if (now - it->second.seen > std::chrono::hours(1)) it = g_last.erase(it);
            else ++it;
        }
        g_last_prune = now;
    }

    const bool need_h = std::isnan(f.speed_ms) || std::isnan(f.heading_deg);
    const bool need_v = std::isnan(f.climb_ms);

    auto it = g_last.find(f.serial);
    if (it != g_last.end() && (need_h || need_v)) {
        const LastFix& p = it->second;
        double dt = t_now - p.t_day;
        if (dt < 0.0) dt += 86400.0;
        if (dt >= 0.8 && dt <= 30.0) {
            constexpr double kPi = 3.14159265358979323846;
            constexpr double kEarth = 6371000.0;
            const double dlat = (f.lat - p.lat) * kPi / 180.0;
            const double dlon = (f.lon - p.lon) * kPi / 180.0;
            const double mlat = (f.lat + p.lat) * 0.5 * kPi / 180.0;
            const double dN = dlat * kEarth;
            const double dE = dlon * std::cos(mlat) * kEarth;
            const double vH = std::sqrt(dN * dN + dE * dE) / dt;
            double vD = std::atan2(dE, dN) * 180.0 / kPi;
            if (vD < 0.0) vD += 360.0;
            const double vV = (f.alt_m - p.alt) / dt;

            if (need_h && vH < 300.0) {
                if (std::isnan(f.speed_ms)) f.speed_ms = vH;
                if (std::isnan(f.heading_deg)) f.heading_deg = vD;
            }
            if (need_v && vV > -200.0 && vV < 200.0) f.climb_ms = vV;
        }
    }

    LastFix& n = g_last[f.serial];
    n.t_day = t_now;
    n.lat = f.lat;
    n.lon = f.lon;
    n.alt = f.alt_m;
    n.seen = now;
}
