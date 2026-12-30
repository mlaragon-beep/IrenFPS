// FPS Boost 3: adaptive, Catalyst-style performance plugin for Perlin.
//
// Static tuning (your base settings)
//   CPU: entity / block entity / name tag distance, particle cap, texture animation rate,
//        camera frustum culling of entities.
//   GPU: effect switches (shadows, weather, clouds, glint, ...), render resolution, shadow distance,
//        render distance.
// Adaptive mode
//   Frame times are recorded from the Frame event. Every few seconds the plugin computes average FPS
//   and the 1% low. If either misses the target it decides whether the frame is GPU- or CPU-bound
//   (from GpuFrameTrace) and steps the matching group of settings down; when there is plenty of
//   headroom it steps them back up. Original game options are restored when you turn it off.
#include <perlin/perlin.hpp>
#include <perlin/gen/calls.hpp>

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <mod_settings.hpp>
#include <string>
#include <vector>

using namespace perlin;

class FpsBoost : public Plugin {
public:
    void registerCommands(Context& ctx) override {
        ctx.command<"fpsboost">("FPS Boost: status | stats", [this](std::optional<std::string> arg) {
            if (arg && *arg == "stats") {
                stats_ = !stats_;
                (void)act::message("FPS Boost stats {}", stats_ ? "on" : "off");
                return;
            }
            (void)act::message("FPS Boost: avg {:.0f} fps, 1% low {:.0f}, CPU level {}, GPU level {}, {} culled. API: limits {} switches {} filter {} trace {}",
                               avg_, low1_, cpuLevel_, gpuLevel_, hidden_.size(), ok(limitsOk_), ok(switchesOk_), ok(filterOk_), ok(traceOk_));
        });
    }

    void onEnable(Context& ctx) override { ctx.hud<"stats">(this, &FpsBoost::drawStats); }

    void onDisable(Context&) override {
        (void)api::render_limits_set(abi::RenderLimits{});
        (void)api::render_switches_set(abi::RenderSwitches{});
        (void)api::actor_filter_set({}, {});
        hidden_.clear();
        for (const auto& [k, v] : saved_)
            (void)act::set_option(k, v);
        saved_.clear();
        optKey_.clear();
    }

    void onFrame(const abi::EventFrame& f) {
        if (f.dt <= 0 || f.dt > 0.5f) // ignore loading hitches so they don't trigger a downgrade
            return;
        dts_.push_back(f.dt);
        sum_ += f.dt;
        while (sum_ > 10.0 && !dts_.empty()) {
            sum_ -= dts_.front();
            dts_.erase(dts_.begin());
        }
    }

    void onTick() {
        ++tick_;
        if (tick_ % 10 == 0)
            pollTrace();
        if (tick_ % 20 == 0)
            applyAll();
        if (tick_ % 2 == 0)
            frustumCull();
        const int interval = settings::strength == settings::Strength::Aggressive ? 3 : 5; // seconds
        if (tick_ % (20 * interval) == 0)
            evaluate();
    }

private:
    static const char* ok(int v) { return v < 0 ? "?" : (v ? "ok" : "UNSUPPORTED"); }
    int maxLevel() const {
        switch (static_cast<settings::Strength>(settings::strength)) {
            case settings::Strength::Gentle: return 2;
            case settings::Strength::Aggressive: return 4;
            default: return 3;
        }
    }

    // ---- frame statistics -------------------------------------------------------------------
    void computeStats() {
        avg_ = low1_ = 0;
        if (dts_.size() < 30 || sum_ <= 0)
            return;
        avg_ = static_cast<double>(dts_.size()) / sum_;
        std::vector<float> s(dts_);
        std::sort(s.begin(), s.end(), std::greater<float>());
        const size_t n = std::max<size_t>(1, s.size() / 100);
        double worst = 0;
        for (size_t i = 0; i < n; ++i)
            worst += s[i];
        low1_ = 1.0 / (worst / static_cast<double>(n));
    }

    void pollTrace() {
        auto r = api::gpu_frame_trace(lastSeq_, 120);
        traceOk_ = r.has_value() ? 1 : 0;
        if (!r)
            return;
        for (const auto& s : r->samples) {
            lastSeq_ = std::max(lastSeq_, s.sequence);
            if (s.frameMs > 0 && s.gpuMs > 0) {
                gpuMsSum_ += s.gpuMs;
                frameMsSum_ += s.frameMs;
            }
        }
    }

    void evaluate() {
        computeStats();
        if (!settings::adaptive || avg_ <= 0 || sum_ < 4.0)
            return;
        const double target = settings::target_fps;
        const bool slow = avg_ < target * 0.95 || low1_ < target * 0.55;
        const bool plenty = avg_ > target * 1.25 && low1_ > target * 0.8;
        bool changed = false;

        if (slow) {
            calm_ = 0;
            // 0 = CPU bound, 1 = GPU bound, -1 unknown
            int bound = -1;
            if (frameMsSum_ > 0) {
                const double ratio = gpuMsSum_ / frameMsSum_;
                bound = ratio > 0.75 ? 1 : (ratio < 0.5 ? 0 : -1);
            }
            if (bound < 0)
                bound = flip_ ^= 1; // unknown: alternate
            const int lim = maxLevel();
            if (bound == 1 && gpuLevel_ < lim) {
                gpuLevel_++;
                history_.push_back('G');
                changed = true;
            } else if (cpuLevel_ < lim) {
                cpuLevel_++;
                history_.push_back('C');
                changed = true;
            } else if (gpuLevel_ < lim) {
                gpuLevel_++;
                history_.push_back('G');
                changed = true;
            }
        } else if (plenty && !history_.empty()) {
            if (++calm_ >= 2) { // two good checks in a row before restoring quality
                calm_ = 0;
                (history_.back() == 'G' ? gpuLevel_ : cpuLevel_)--;
                history_.pop_back();
                changed = true;
            }
        } else {
            calm_ = 0;
        }
        if (changed) {
            dts_.clear(); // measure the new settings from scratch
            sum_ = 0;
            gpuMsSum_ = frameMsSum_ = 0;
            applyAll();
        }
    }

    // ---- applying settings ------------------------------------------------------------------
    static float dist(double base, double lvl) { // distances: 0 = keep game value
        if (lvl <= 0) return base > 0 ? static_cast<float>(base) : -1.0f;
        return static_cast<float>(base > 0 ? std::min(base, lvl) : lvl);
    }

    void applyAll() {
        static constexpr double kEnt[5] = {0, 64, 48, 32, 24}, kBe[5] = {0, 48, 32, 24, 16}, kNt[5] = {0, 32, 24, 16, 8};
        static constexpr int kPart[5] = {-1, 1000, 500, 200, 50}, kTex[5] = {-1, -1, -1, 10, 4};
        const int c = std::clamp(cpuLevel_, 0, 4), g = std::clamp(gpuLevel_, 0, 4);

        abi::RenderLimits l;
        if (settings::limits || c > 0) {
            l.entityDistance = dist(settings::limits ? static_cast<double>(settings::entity_distance) : 0, kEnt[c]);
            l.blockEntityDistance = dist(settings::limits ? static_cast<double>(settings::block_entity_distance) : 0, kBe[c]);
            l.nameTagDistance = dist(settings::limits ? static_cast<double>(settings::name_tag_distance) : 0, kNt[c]);
            const int bp = settings::limits ? static_cast<int>(settings::particle_limit) : -1;
            l.particles = kPart[c] < 0 ? bp : (bp < 0 ? kPart[c] : std::min(bp, kPart[c]));
            const double bt = settings::limits ? static_cast<double>(settings::texture_fps) : -1;
            l.textureFps = kTex[c] < 0 ? static_cast<float>(bt) : (bt < 0 ? static_cast<float>(kTex[c]) : static_cast<float>(std::min<double>(bt, kTex[c])));
        }
        limitsOk_ = api::render_limits_set(l).has_value() ? 1 : 0;

        abi::RenderSwitches s;
        s.entityShadows = !(settings::no_entity_shadows || g >= 1);
        s.particles = !settings::no_particles;
        s.breakParticles = !(settings::no_break_particles || g >= 4);
        s.weather = !(settings::no_weather || g >= 3);
        s.clouds = !(settings::no_clouds || g >= 2);
        s.enchantGlint = !(settings::no_glint || g >= 2);
        s.vignette = !(settings::no_vignette || g >= 3);
        s.beaconBeams = !(settings::no_beacon_beams || g >= 4);
        switchesOk_ = api::render_switches_set(s).has_value() ? 1 : 0;

        applyOptions(g);
        if (!warned_ && limitsOk_ >= 0) {
            warned_ = true;
            if (!limitsOk_ || !switchesOk_)
                (void)act::message("FPS Boost: this Perlin version does not support {}. Update the Perlin app to use it.",
                                   !limitsOk_ ? "render limits" : "render switches");
        }
    }

    void applyOptions(int g) {
        static constexpr double kRes[5] = {0, 90, 80, 70, 60}, kShadow[5] = {0, 32, 24, 16, 8};
        static constexpr int kRd[5] = {0, 0, 12, 8, 6};
        const int baseRd = static_cast<int>(settings::render_distance);
        const int baseRes = static_cast<int>(settings::render_resolution);
        const int baseSd = static_cast<int>(settings::shadow_distance);

        // render distance: user value (or the game's original) capped by the level
        int rd = baseRd;
        if (kRd[g] > 0) {
            save("renderDistance");
            const int orig = saved_.count("renderDistance") ? std::atoi(saved_["renderDistance"].c_str()) : 0;
            const int cur = baseRd > 0 ? baseRd : orig;
            rd = cur > 0 ? std::min(cur, kRd[g]) : kRd[g];
        }
        const int res = kRes[g] > 0 ? (baseRes > 0 ? static_cast<int>(std::min<double>(baseRes, kRes[g])) : static_cast<int>(kRes[g])) : baseRes;
        const int sd = kShadow[g] > 0 ? (baseSd > 0 ? static_cast<int>(std::min<double>(baseSd, kShadow[g])) : static_cast<int>(kShadow[g])) : baseSd;

        const std::string key = std::to_string(rd) + "," + std::to_string(res) + "," + std::to_string(sd);
        if (key == optKey_)
            return;
        optKey_ = key;
        setOrRestore("renderDistance", rd > 0 ? std::to_string(rd) : "");
        setOrRestore("shadowDistance", sd > 0 ? std::to_string(sd) : "");
        if (res > 0) {
            save("renderResolution"); // scale is undocumented: follow whether the current value is a fraction or a percent
            const double was = std::atof(saved_["renderResolution"].c_str());
            const double v = was > 0 && was <= 1.5 ? res / 100.0 : static_cast<double>(res);
            (void)act::set_option("renderResolution", std::to_string(v));
        } else {
            setOrRestore("renderResolution", "");
        }
    }

    void save(const std::string& key) {
        if (saved_.count(key))
            return;
        if (auto v = game::option_text(key))
            saved_[key] = *v;
    }

    void setOrRestore(const std::string& key, const std::string& value) {
        if (!value.empty()) {
            save(key);
            (void)act::set_option(key, value);
        } else if (auto it = saved_.find(key); it != saved_.end()) {
            (void)act::set_option(key, it->second);
            saved_.erase(it);
        }
    }

    // ---- frustum culling (CPU) --------------------------------------------------------------
    void frustumCull() {
        static const double kRad = 3.14159265358979323846 / 180.0;
        std::vector<uint64_t> now;
        const auto persp = game::perspective();
        const bool want = settings::frustum || cpuLevel_ >= 2;
        if (want && persp && *persp == abi::Perspective::FirstPerson) {
            auto me = game::player();
            auto look = game::look();
            auto scr = game::screen();
            auto list = game::entities();
            if (me && look && scr && list && scr->framebufferHeight > 0) {
                double fov = 70;
                if (auto t = game::option_text("fov"))
                    fov = std::clamp(std::atof(t->c_str()), 30.0, 140.0);
                const double aspect = static_cast<double>(scr->framebufferWidth) / scr->framebufferHeight;
                const double vHalf = fov * kRad / 2.0;
                const double hHalf = std::atan(std::tan(vHalf) * aspect);
                const double margin = static_cast<double>(settings::frustum_margin) * kRad;
                const double minD = settings::frustum_min_distance;

                const double yaw = look->yaw * kRad, pitch = look->pitch * kRad;
                const double fx = -std::sin(yaw) * std::cos(pitch), fy = -std::sin(pitch), fz = std::cos(yaw) * std::cos(pitch);
                const double rx = -std::cos(yaw), ry = 0, rz = -std::sin(yaw);
                const double ux = ry * fz - rz * fy, uy = rz * fx - rx * fz, uz = rx * fy - ry * fx;
                const double ex = me->x, ey = me->y + me->eyeHeight, ez = me->z;

                for (const auto& e : *list) {
                    if (e.isSelf)
                        continue;
                    const double vx = e.x - ex, vy = e.y + 0.9 - ey, vz = e.z - ez;
                    const double d = std::sqrt(vx * vx + vy * vy + vz * vz);
                    if (d < minD)
                        continue;
                    const double depth = vx * fx + vy * fy + vz * fz;
                    bool outside = depth <= 0;
                    if (!outside) {
                        const double x = vx * rx + vy * ry + vz * rz, y = vx * ux + vy * uy + vz * uz;
                        const double extra = std::atan2(2.5, depth) + margin;
                        outside = std::atan2(std::fabs(x), depth) > hHalf + extra || std::atan2(std::fabs(y), depth) > vHalf + extra;
                    }
                    if (outside)
                        now.push_back(e.runtimeId);
                }
                std::sort(now.begin(), now.end());
            }
        }
        if (now != hidden_) {
            hidden_ = std::move(now);
            filterOk_ = api::actor_filter_set({}, hidden_).has_value() ? 1 : 0;
        }
    }

    void drawStats(ui::Canvas& g) {
        if (!stats_)
            return;
        computeStats();
        g.text(4, 40, std::format("FPS avg {:.0f}  1% low {:.0f}  target {}", avg_, low1_, static_cast<int>(settings::target_fps)),
               {.color = Rgba::gold});
        g.text(4, 52, std::format("CPU lvl {}  GPU lvl {}  gpu/frame {:.0f}%  culled {}", cpuLevel_, gpuLevel_,
                                  frameMsSum_ > 0 ? 100.0 * gpuMsSum_ / frameMsSum_ : 0.0, hidden_.size()),
               {.color = Rgba::gold});
    }

    std::vector<float> dts_;
    double sum_ = 0, avg_ = 0, low1_ = 0, gpuMsSum_ = 0, frameMsSum_ = 0;
    uint64_t lastSeq_ = 0;
    int cpuLevel_ = 0, gpuLevel_ = 0, calm_ = 0, flip_ = 0, tick_ = 0;
    int limitsOk_ = -1, switchesOk_ = -1, filterOk_ = -1, traceOk_ = -1;
    bool warned_ = false, stats_ = false;
    std::string history_;
    std::vector<uint64_t> hidden_;
    std::map<std::string, std::string> saved_;
    std::string optKey_;
};
PERLIN_REGISTER(FpsBoost)
