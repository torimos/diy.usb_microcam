#include "camera.hpp"
#include "display.hpp"
#include "platform.hpp"
#include "touch.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <optional>
#include <unistd.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

extern char** environ;

namespace {

using namespace microcam;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct Options {
    CameraOptions camera;
    std::string framebuffer = "/dev/fb0";
    std::string screenshots = "screenshots";
    std::string settings_file = ".microcam-timeout";
    std::string touch_path;
    std::string touch_name = "waveshare";
    std::string gpio_chip = "/dev/gpiochip0";
    unsigned gpio_line = 26;
    std::chrono::seconds idle{300};
    bool power_enabled = false;
    bool backlight = true;
    bool vt = true;
    bool fill = false;
    bool osd = true;
};

void usage(std::ostream& out) {
    out << R"(Usage: cam_viewer [options]
Full-screen USB camera viewer for a Linux framebuffer and evdev touchscreen.

  --device PATH       V4L2 capture node (default: find a USB camera)
  --size WIDTHxHEIGHT Request capture size (default: 640x480)
  --fps N             Request capture rate (default: 30)
  --fixed-exposure-fps Prevent auto exposure from lowering the camera frame rate
  --fb PATH           Framebuffer (default: /dev/fb0)
  --screenshots DIR   Screenshot folder (default: screenshots)
  --touch PATH        Touch event node; overrides name matching
  --touch-name TEXT   Case-insensitive device name match (default: waveshare)
                      Use an empty string for any compatible touchscreen
  --idle SECONDS      Initial backlight timeout before a setting is saved (default: 300)
  --settings-file PATH File used to save screen timeout and camera resolution
  --gpio-chip PATH    GPIO chip (default: /dev/gpiochip0)
  --gpio-line N       Active-low line offset (default: 26, BCM GPIO 26 on Pi 3)
  --allow-shutdown    Show a power button that can shut down the Pi
  --no-backlight      Leave the GPIO untouched
  --fill              Fill the screen by cropping the picture
  --no-osd            Hide zoom, camera and FPS overlay
  --no-vt             Don't take over the virtual console and its framebuffer
  -h, --help          Show this help

Double-tap to cycle zoom 1x / 2.5x / 5x. Zoom starts locked; tap the lock icon to unlock.
Tap to wake the backlight. Ctrl+C stops the viewer.
)";
}

int number(std::string_view arg, int min, int max, std::string_view option) {
    int value = 0;
    const auto result = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    if (result.ec != std::errc{} || result.ptr != arg.data() + arg.size() || value < min || value > max) {
        throw std::invalid_argument(std::string(option) + " expects an integer from " +
                                    std::to_string(min) + " to " + std::to_string(max));
    }
    return value;
}

Options parse(int argc, char* argv[], bool& help) {
    Options opts;
    for (int i = 1; i < argc; ++i) {
        const std::string_view option = argv[i];
        const auto next = [&]() -> std::string_view {
            if (++i == argc || std::string_view(argv[i]).substr(0, 2) == "--") {
                throw std::invalid_argument(std::string(option) + " requires a value");
            }
            return argv[i];
        };
        if (option == "-h" || option == "--help") { help = true; return opts; }
        if (option == "--device") opts.camera.device = next();
        else if (option == "--size") {
            const auto size = next();
            const auto x = size.find('x');
            if (x == std::string_view::npos) throw std::invalid_argument("--size expects WIDTHxHEIGHT");
            opts.camera.width = number(size.substr(0, x), 1, 8192, "--size width");
            opts.camera.height = number(size.substr(x + 1), 1, 8192, "--size height");
        } else if (option == "--fps") opts.camera.fps = number(next(), 1, 240, option);
        else if (option == "--fixed-exposure-fps") opts.camera.fixed_exposure_fps = true;
        else if (option == "--fb") opts.framebuffer = next();
        else if (option == "--screenshots") opts.screenshots = next();
        else if (option == "--touch") opts.touch_path = next();
        else if (option == "--touch-name") opts.touch_name = next();
        else if (option == "--settings-file") opts.settings_file = next();
        else if (option == "--idle") opts.idle = std::chrono::seconds(number(next(), 0, 86400, option));
        else if (option == "--gpio-chip") opts.gpio_chip = next();
        else if (option == "--gpio-line") opts.gpio_line = number(next(), 0, 65535, option);
        else if (option == "--allow-shutdown") opts.power_enabled = true;
        else if (option == "--no-backlight") opts.backlight = false;
        else if (option == "--fill") opts.fill = true;
        else if (option == "--no-osd") opts.osd = false;
        else if (option == "--no-vt") opts.vt = false;
        else throw std::invalid_argument("unknown option: " + std::string(option));
    }
    return opts;
}

struct SavedSettings {
    std::chrono::seconds timeout;
    std::optional<CaptureSize> resolution;
};

SavedSettings load_settings(const Options& opts) {
    SavedSettings settings{opts.idle, std::nullopt};
    std::ifstream input(opts.settings_file);
    int minutes;
    if (!(input >> minutes) || minutes < 0 || minutes > 30) return settings;
    settings.timeout = std::chrono::minutes(minutes);
    int width, height;
    std::string extra;
    if (input >> width >> height && width > 0 && width <= 8192 && height > 0 && height <= 8192 &&
        !(input >> extra)) {
        settings.resolution = CaptureSize{width, height};
    }
    return settings;
}

bool save_settings(const std::string& path, int minutes, std::optional<CaptureSize> resolution) {
    auto value = std::to_string(minutes) + '\n';
    if (resolution) {
        value += std::to_string(resolution->width) + ' ' + std::to_string(resolution->height) + '\n';
    }
    std::string temporary = path + ".XXXXXX";
    const int fd = ::mkstemp(temporary.data());
    if (fd < 0) return false;
    const auto written = ::write(fd, value.data(), value.size());
    const int closed = ::close(fd);
    if (written == static_cast<ssize_t>(value.size()) && closed == 0 &&
        ::rename(temporary.c_str(), path.c_str()) == 0) return true;
    ::unlink(temporary.c_str());
    return false;
}

bool request_poweroff() {
    char program[] = "/usr/bin/systemctl";
    char nonblocking[] = "--no-block";
    char no_prompt[] = "--no-ask-password";
    char action[] = "poweroff";
    char* const args[] = {program, nonblocking, no_prompt, action, nullptr};
    pid_t child;
    const int error = ::posix_spawn(&child, program, nullptr, nullptr, args, environ);
    if (error != 0) {
        std::cerr << "[power] could not start systemctl: " << std::strerror(error) << '\n';
        return false;
    }
    int status = 0;
    pid_t waited;
    do {
        waited = ::waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

int run(const Options& opts) {
    StopSignal stop;
    Console console(opts.vt);
    Framebuffer display(opts.framebuffer);
    if (!console.warning().empty()) std::cerr << "[console] " << console.warning() << '\n';
    display.clear();  // Erase boot and login text left on the screen.
    Backlight backlight;
    std::string error;
    auto saved_settings = load_settings(opts);
    auto idle_timeout = saved_settings.timeout;
    bool idle_enabled = opts.backlight;
    if (opts.backlight && !backlight.open(opts.gpio_chip, opts.gpio_line, error)) {
        std::cerr << "[backlight] " << error << "; continuing without backlight control\n";
        idle_enabled = false;
    }
    if (idle_enabled) {
        std::cerr << "[backlight] on at startup: " << opts.gpio_chip << " line " << opts.gpio_line
                  << ", idle_timeout_s=" << idle_timeout.count() << " (0=off)\n";
    } else if (!opts.backlight) {
        std::cerr << "[backlight] GPIO control disabled\n";
    }
    std::cerr << "[display] " << opts.framebuffer << ' ' << display.width() << 'x' << display.height() << '\n';

    Camera camera;
    Frame frame;
    TouchDevice touch;
    Viewport view(display.width(), display.height(), opts.fill);
    view.set_locked(true);  // Start with zoom locked; the lock icon unlocks it.
    auto now = Clock::now();
    auto next_camera = now, next_touch = now, last_activity = now;
    auto camera_deadline = now, rate_start = now, asleep_since = now;
    auto feedback_until = now, flash_until = now, next_screenshot = now;
    auto feedback = Framebuffer::CaptureFeedback::ready;
    bool capture_flash = false;
    bool settings_open = false;
    std::string_view settings_error;
    std::vector<CaptureSize> resolutions;
    std::size_t resolution_index = 0;
    int settings_minutes = 0;
    auto power_deadline = now;
    bool power_open = false;
    bool power_failed = false;
    int displayed_seconds = 0;
    bool asleep = false, redraw = true, have_frame = false, fresh_frame = false, touch_missing = false;
    unsigned shown_frames = 0;
    double fps = 0;
    std::string camera_error;

    const auto reset_rate = [&] {
        rate_start = Clock::now();
        shown_frames = 0;
        fps = 0;
    };
    const auto wake = [&](std::string_view reason) {
        if (!asleep) return;
        if (!backlight.set(true, error)) {
            std::cerr << "[backlight] could not turn on: reason=" << reason << ", error=" << error << '\n';
            idle_enabled = false;
        } else {
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now() - asleep_since);
            std::cerr << "[backlight] on: reason=" << reason << ", asleep_ms=" << elapsed.count()
                      << ", idle_timeout_s=" << idle_timeout.count() << '\n';
        }
        asleep = false;
        redraw = true;
        reset_rate();
    };
    const auto lose_camera = [&](const std::string& reason) {
        std::cerr << "[camera] lost " << camera.path() << ": " << reason << "; will retry\n";
        camera.close();
        resolutions.clear();
        resolution_index = 0;
        next_camera = Clock::now() + 2s;
        have_frame = false;
        fresh_frame = false;
        redraw = true;
    };

    const auto camera_ready = [&] {
        std::cerr << "[camera] " << camera.name() << " (" << camera.path() << ") "
                  << camera.width() << 'x' << camera.height() << ' ' << camera.format() << '\n';
        camera_error.clear();
        camera_deadline = Clock::now() + 5s;
        reset_rate();
        redraw = true;
    };
    const auto open_camera = [&] {
        if (saved_settings.resolution) {
            auto requested = opts.camera;
            requested.width = saved_settings.resolution->width;
            requested.height = saved_settings.resolution->height;
            requested.exact_size = true;
            if (camera.open(requested, error)) return true;
        }
        return camera.open(opts.camera, error);
    };

    for (;;) {
        now = Clock::now();
        if (power_open && now >= power_deadline) {
            power_open = false;
            touch.discard_current_touch();
            std::cerr << "[power] confirmation expired\n";
            redraw = true;
        }
        if (power_open) {
            const int seconds_left = std::chrono::ceil<std::chrono::seconds>(power_deadline - now).count();
            if (displayed_seconds != seconds_left) {
                displayed_seconds = seconds_left;
                redraw = true;
            }
        }
        if (capture_flash && now >= flash_until) {
            capture_flash = false;
            redraw = true;
        }
        if (feedback != Framebuffer::CaptureFeedback::ready && now >= feedback_until) {
            feedback = Framebuffer::CaptureFeedback::ready;
            redraw = true;
        }
        if (touch.fd() < 0 && now >= next_touch) {
            if (touch.open(opts.touch_path, opts.touch_name)) {
                std::cerr << "[touch] " << touch.name() << " (" << touch.path() << ")\n";
                touch_missing = false;
                last_activity = Clock::now();
            } else if (!touch_missing) {
                std::cerr << "[touch] no accessible matching touchscreen; retrying (see --touch and --touch-name)\n";
                touch_missing = true;
            }
            next_touch = Clock::now() + 2s;
        }
        if (camera.fd() < 0 && now >= next_camera) {
            error.clear();
            if (open_camera()) {
                camera_ready();
            } else if (error != camera_error) {
                std::cerr << "[camera] " << error << "; retrying\n";
                camera_error = error;
            }
            next_camera = Clock::now() + 2s;
        }
        now = Clock::now();
        if (camera.fd() >= 0 && now >= camera_deadline) lose_camera("no usable frames for 5 seconds");
        if (!asleep && !settings_open && !power_open && idle_enabled && idle_timeout > 0s &&
            touch.fd() >= 0 && now - last_activity >= idle_timeout) {
            if (backlight.set(false, error)) {
                asleep = true;
                asleep_since = now;
                const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_activity);
                std::cerr << "[backlight] off: reason=idle timeout, idle_ms=" << idle.count()
                          << ", idle_timeout_s=" << idle_timeout.count() << '\n';
            } else {
                std::cerr << "[backlight] could not turn off: " << error << '\n';
                idle_enabled = false;
            }
        }

        if (!asleep && redraw) {
            if (power_open) {
                display.draw_power_prompt(displayed_seconds, power_failed);
            } else if (settings_open) {
                const auto resolution = resolutions.empty() ? std::string("UNAVAILABLE") :
                    std::to_string(resolutions[resolution_index].width) + "X" +
                    std::to_string(resolutions[resolution_index].height);
                display.draw_settings(settings_minutes, resolution, resolution_index > 0,
                                      resolution_index + 1 < resolutions.size(), settings_error);
            } else if (have_frame) {
                const auto src = view.source(), dst = view.destination();
                if (fresh_frame) ++shown_frames;
                fresh_frame = false;
                const std::chrono::duration<double> elapsed = Clock::now() - rate_start;
                if (elapsed >= 1s) {
                    fps = shown_frames / elapsed.count();
                    rate_start = Clock::now();
                    shown_frames = 0;
                }
                char label[128];
                std::string_view status;
                if (opts.osd) {
                    std::snprintf(label, sizeof(label), "ZOOM %.1fX\nFPS %.1f", view.zoom(), fps);
                    status = label;
                }
                display.draw(frame.pixels.data(), frame.width, frame.height,
                             src.x, src.y, src.w, src.h, dst.x, dst.y, dst.w, dst.h,
                             status, feedback, capture_flash, view.locked(), opts.power_enabled);
            } else {
                display.message(camera.fd() < 0 ? "NO CAMERA - WAITING" : "WAITING FOR VIDEO");
            }
            redraw = false;
        }

        auto deadline = camera.fd() < 0 ? next_camera : camera_deadline;
        if (power_open) deadline = std::min(deadline, power_deadline -
            std::chrono::seconds(displayed_seconds - 1));
        if (feedback != Framebuffer::CaptureFeedback::ready) deadline = std::min(deadline, feedback_until);
        if (capture_flash) deadline = std::min(deadline, flash_until);
        if (touch.fd() < 0) deadline = std::min(deadline, next_touch);
        else if (!asleep && !settings_open && !power_open && idle_enabled && idle_timeout > 0s) {
            deadline = std::min(deadline, last_activity + idle_timeout);
        }
        const auto wait = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        pollfd fds[] = {{stop.fd(), POLLIN, 0}, {touch.fd(), POLLIN, 0}, {camera.fd(), POLLIN, 0}};
        if (poll(fds, 3, static_cast<int>(std::max(wait, 0ms).count())) < 0) {
            if (errno == EINTR) continue;
            throw std::runtime_error(std::string("poll: ") + std::strerror(errno));
        }
        if (fds[0].revents != 0) break;

        constexpr short gone = POLLERR | POLLHUP | POLLNVAL;
        if (fds[1].revents & (POLLIN | gone)) {
            if (fds[1].revents & POLLIN) {
                const double zoom_before = view.zoom();
                const bool dialog_open = settings_open || power_open;
                const bool buttons_visible = have_frame && !asleep && !dialog_open;
                const auto update = touch.read_events(view, asleep,
                    buttons_visible ? display.screenshot_touch_area() : Rect{},
                    buttons_visible ? display.reset_touch_area() : Rect{},
                    buttons_visible ? display.lock_touch_area() : Rect{},
                    buttons_visible ? display.settings_touch_area(opts.power_enabled) : Rect{},
                    dialog_open, buttons_visible && opts.power_enabled ? display.power_touch_area() : Rect{});
                if (update.power) {
                    touch.discard_current_touch();
                    power_deadline = Clock::now() + 15s;
                    power_open = true;
                    power_failed = false;
                    std::cerr << "[power] confirmation opened\n";
                    redraw = true;
                } else if (power_open && update.dialog_tap) {
                    const auto layout = display.power_layout();
                    const auto& tap = *update.dialog_tap;
                    if (Clock::now() >= power_deadline || touch.fd() < 0 || (fds[1].revents & gone)) {
                        // Expiration and disconnect are handled without processing the tap.
                    } else if (tap.inside(layout.cancel) || !layout.panel.contains(tap.x, tap.y)) {
                        power_open = false;
                        touch.discard_current_touch();
                        std::cerr << "[power] confirmation canceled\n";
                    } else if (tap.inside(layout.shutdown)) {
                        std::cerr << "[power] shutdown confirmed\n";
                        if (request_poweroff()) {
                            display.message("SHUTTING DOWN");
                            return 0;
                        }
                        std::cerr << "[power] shutdown request failed\n";
                        power_failed = true;
                    }
                    redraw = true;
                } else if (update.settings) {
                    settings_open = true;
                    settings_error = {};
                    resolutions = camera.capture_sizes();
                    const auto current = std::find(resolutions.begin(), resolutions.end(),
                        CaptureSize{camera.width(), camera.height()});
                    resolution_index = static_cast<std::size_t>(current - resolutions.begin());
                    settings_minutes = std::clamp<int>(
                        std::chrono::ceil<std::chrono::minutes>(idle_timeout).count(), 0, 30);
                    redraw = true;
                } else if (settings_open && update.dialog_tap) {
                    const auto x = update.dialog_tap->x, y = update.dialog_tap->y;
                    const auto layout = display.settings_layout();
                    settings_error = {};
                    if (layout.smaller.contains(x, y) && resolution_index > 0) --resolution_index;
                    else if (layout.larger.contains(x, y) && resolution_index + 1 < resolutions.size()) ++resolution_index;
                    else if (layout.minus.contains(x, y)) settings_minutes = std::max(0, settings_minutes - 1);
                    else if (layout.plus.contains(x, y)) settings_minutes = std::min(30, settings_minutes + 1);
                    else if (layout.off.contains(x, y)) settings_minutes = 0;
                    else if (!layout.panel.contains(x, y)) settings_open = false;
                    else if (layout.done.contains(x, y)) {
                        auto preferred = saved_settings.resolution;
                        const CaptureSize previous{camera.width(), camera.height()};
                        const bool resize = camera.fd() >= 0 && !resolutions.empty() &&
                                            !(resolutions[resolution_index] == previous);
                        CameraOptions requested = opts.camera;
                        if (resize) {
                            preferred = resolutions[resolution_index];
                            requested.device = camera.path();
                            requested.width = preferred->width;
                            requested.height = preferred->height;
                            requested.exact_size = true;
                            have_frame = fresh_frame = false;
                            if (!camera.open(requested, error)) {
                                std::cerr << "[settings] resolution change failed: " << error << '\n';
                                settings_error = "RESOLUTION FAILED";
                            }
                        }
                        if (settings_error.empty()) {
                            if (save_settings(opts.settings_file, settings_minutes, preferred)) {
                                idle_timeout = std::chrono::minutes(settings_minutes);
                                saved_settings.resolution = preferred;
                                settings_open = false;
                                std::cerr << "[settings] screen timeout set to " << settings_minutes << " min\n";
                            } else {
                                std::cerr << "[settings] could not save " << opts.settings_file << '\n';
                                settings_error = "SAVE FAILED";
                            }
                        }
                        if (resize) {
                            if (!settings_error.empty()) {
                                requested.width = previous.width;
                                requested.height = previous.height;
                                if (!camera.open(requested, error)) lose_camera(error);
                            }
                            if (camera.fd() >= 0) camera_ready();
                            last_activity = Clock::now();
                            redraw = true;
                            continue; // poll events belong to the previous camera descriptor.
                        }
                    }
                    redraw = true;
                }
                if (update.screenshot && Clock::now() >= next_screenshot) {
                    try {
                        std::string path;
                        display.save_screenshot(opts.screenshots, path);
                        std::cerr << "[screenshot] saved " << path << '\n';
                        feedback = Framebuffer::CaptureFeedback::saved;
                        capture_flash = true;
                        flash_until = Clock::now() + 140ms;
                    } catch (const std::exception& e) {
                        std::cerr << "[screenshot] " << e.what() << '\n';
                        feedback = Framebuffer::CaptureFeedback::failed;
                    }
                    const auto completed = Clock::now();
                    feedback_until = completed + 1200ms;
                    next_screenshot = completed + 500ms;
                    redraw = true;
                }
                if (view.zoom() != zoom_before) {
                    std::cerr << "[touch] zoom " << zoom_before << "x -> " << view.zoom() << "x\n";
                }
                if (update.activity) {
                    last_activity = Clock::now();
                    wake("touch activity");
                }
                redraw = redraw || update.changed;
            }
            if (touch.fd() < 0 || (fds[1].revents & gone)) {
                touch.close();
                if (power_open) {
                    power_open = false;
                    redraw = true;
                    std::cerr << "[power] confirmation canceled: touchscreen disconnected\n";
                }
                std::cerr << "[touch] disconnected; will retry\n";
                next_touch = Clock::now() + 2s;
                wake("touchscreen disconnected");
            }
        }
        if (fds[2].revents & gone) {
            lose_camera("device disconnected or stopped streaming");
        } else if (fds[2].revents & POLLIN) {
            error.clear();
            const auto result = camera.latest(frame, !asleep && !settings_open && !power_open, error);
            if (result == Camera::Read::disconnected) lose_camera(error);
            else if (result == Camera::Read::frame) {
                camera_deadline = Clock::now() + 5s;
                view.set_camera(frame.width, frame.height);
                have_frame = true;
                fresh_frame = true;
                redraw = true;
            } else if (asleep || settings_open || power_open) {
                camera_deadline = Clock::now() + 5s;
            }
        }
    }
    if (asleep) wake("viewer shutdown");
    display.clear();
    return 0;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        bool help = false;
        const auto options = parse(argc, argv, help);
        if (help) { usage(std::cout); return 0; }
        return run(options);
    } catch (const std::exception& e) {
        std::cerr << "cam_viewer: " << e.what() << '\n';
        return 1;
    }
}
