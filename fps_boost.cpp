// FPS Boost 2: a Catalyst-style performance plugin for Perlin.
//
//  * RenderLimits : entity / block entity / name tag distance, particle cap, texture animation rate.
//  * RenderSwitches: turn off entity shadows, particles, weather, clouds, glint, ... in one go.
//  * Game options : render distance, render resolution %, shadow distance (restored on disable).
//  * Frustum culling: every other tick, entities outside the camera view cone (plus a margin) are
//    handed to ActorFilterSet, so they are not drawn. They still exist and can still be hit.
#include <perlin/perlin.hpp>
#include <perlin/gen/calls.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <mod_settings.hpp>
#include <string>
#include <vector>

using namespace perlin;

class FpsBoost : public Plugin {
public:
    void registerCommands(Context& ctx) override {
        ctx.command<"fpsboost">("FPS Boost: status", [this](std::optional<std::string>) {
            (void)act::message("FPS Boost: {} entities culled by view", hidden_.size());
        });
    }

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

    void onTick() {
        if (tick_++ % 20 == 0)
            applyAll();
        if (tick_ % 2 == 0)
            frustumCull();
    }

private:
    static float opt(double v) { return v > 0 ? static_cast<float>(v) : -1.0f; } // 0 = keep game value

    void applyAll() {
        abi::RenderLimits l;
        if (settings::limits) {
            l.entityDistance = opt(settings::entity_distance);
            l.blockEntityDistance = opt(settings::block_entity_distance);
            l.nameTagDistance = opt(settings::name_tag_distance);
            const double tf = settings::texture_fps;
            l.textureFps = tf < 0 ? -1.0f : static_cast<float>(tf);
            l.particles = static_cast<int32_t>(settings::particle_limit);
        }
        (void)api::render_limits_set(l);

        abi::RenderSwitches s;
        s.entityShadows = !settings::no_entity_shadows;
        s.particles = !settings::no_particles;
        s.breakParticles = !settings::no_break_particles;
        s.weather = !settings::no_weather;
        s.clouds = !settings::no_clouds;
        s.enchantGlint = !settings::no_glint;
        s.vignette = !settings::no_vignette;
        s.beaconBeams = !settings::no_beacon_beams;
        (void)api::render_switches_set(s);

        applyOptions();
    }

    // Game options are only written when the setting changed, and the originals are remembered.
    void applyOptions() {
        const int rd = static_cast<int>(settings::render_distance);
        const int res = static_cast<int>(settings::render_resolution);
        const int sd = static_cast<int>(settings::shadow_distance);
        const std::string key = std::to_string(rd) + "," + std::to_string(res) + "," + std::to_string(sd);
        if (key == optKey_)
            return;
        optKey_ = key;
        setOrRestore("renderDistance", rd > 0 ? std::to_string(rd) : "");
        setOrRestore("shadowDistance", sd > 0 ? std::to_string(sd) : "");
        if (res > 0) {
            // The scale of this option is not documented: 0..1 fraction or percent. Follow the current value.
            save("renderResolution");
            const double was = std::atof(saved_["renderResolution"].c_str());
            const double v = was <= 1.5 ? res / 100.0 : static_cast<double>(res);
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

    void frustumCull() {
        static const double kRad = 3.14159265358979323846 / 180.0;
        std::vector<uint64_t> now;
        const auto persp = game::perspective();
        if (settings::frustum && persp && *persp == abi::Perspective::FirstPerson) {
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
                    const double dist = std::sqrt(vx * vx + vy * vy + vz * vz);
                    if (dist < minD)
                        continue;
                    const double depth = vx * fx + vy * fy + vz * fz;
                    bool outside = depth <= 0;
                    if (!outside) {
                        const double x = vx * rx + vy * ry + vz * rz, y = vx * ux + vy * uy + vz * uz;
                        const double extra = std::atan2(2.5, depth) + margin; // size of the mob + margin
                        outside = std::atan2(std::fabs(x), depth) > hHalf + extra ||
                                  std::atan2(std::fabs(y), depth) > vHalf + extra;
                    }
                    if (outside)
                        now.push_back(e.runtimeId);
                }
                std::sort(now.begin(), now.end());
            }
        }
        if (now != hidden_) { // only talk to the host when something changed
            hidden_ = std::move(now);
            (void)api::actor_filter_set({}, hidden_);
        }
    }

    std::vector<uint64_t> hidden_;
    std::map<std::string, std::string> saved_;
    std::string optKey_;
    int tick_ = 0;
};
PERLIN_REGISTER(FpsBoost)
