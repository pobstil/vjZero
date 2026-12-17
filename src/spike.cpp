// spike.cpp - vjZero, a live visual mixer for the Cardputer Zero
// 4 indexed-colour loop layers composited at 320x180 on the GPU, upscaled to HDMI,
// mirrored to the LCD framebuffer, with per-stage timing.
//
// Build: ./build.sh     Run: see README at the end of this file.

#include <SDL.h>
#include <GLES2/gl2.h>
#include <linux/fb.h>
#include <linux/kd.h>
#include <linux/input.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <signal.h>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <vector>
#include <sstream>
#include <fstream>
#include <string>
#include <algorithm>
#include <map>
#include <functional>
#include <random>
#include <thread>
#include <mutex>
#include <atomic>
#include <sys/wait.h>
#include <sys/socket.h>
#include "vjzero_web.h"
#include "vjzero_runtime.h"
#include "vjzero_slave_forward.h"
#include <cerrno>

static const int W = 320, H = 180, NL = 4, NSC = 20;
static volatile sig_atomic_t g_quit = 0;
static void on_sig(int) { g_quit = 1; }
static double now_ms() {
    return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

// ---------------------------------------------------------------- loops

struct Loop {
    std::string name;
    int w = W, h = H, fps = 15, beats = 4, nframes = 0, ncol = 256;
    bool pingpong = false, is_camera = false;
    std::vector<uint16_t> thumb;   // 58x32 still for the gallery
    uint8_t pal[256 * 4];          // RGBA8888
    std::vector<uint8_t> data;     // nframes * W * H indices
};

static bool load_loop(const std::string& path, Loop& L) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> b(n > 0 ? n : 0);
    bool rd = n > 0 && fread(b.data(), 1, n, f) == (size_t)n;
    fclose(f);
    if (!rd || n < 20 || memcmp(b.data(), "LOOP", 4)) return false;
    auto u16 = [&](size_t o) { return (int)(b[o] | (b[o + 1] << 8)); };
    auto u32 = [&](size_t o) {
        return (uint32_t)b[o] | ((uint32_t)b[o + 1] << 8) | ((uint32_t)b[o + 2] << 16) | ((uint32_t)b[o + 3] << 24);
    };
    int ver = u16(4), pf = b[6], comp = b[7];
    L.w = u16(8); L.h = u16(10); L.fps = b[12];
    int flags = b[13];
    L.nframes = u16(14); L.beats = u16(16);
    if (ver != 1 || pf != 0 || comp != 0 || L.w != W || L.h != H || L.nframes < 1) {
        fprintf(stderr, "%s: unsupported (ver %d fmt %d comp %d size %dx%d)\n", path.c_str(), ver, pf, comp, L.w, L.h);
        return false;
    }
    L.pingpong = flags & 1;
    size_t off = 20;
    if (flags & 2) {
        if ((size_t)n < off + 512) return false;
        for (int i = 0; i < 256; i++) {
            int v = u16(off + 2 * i);
            L.pal[i * 4 + 0] = ((v >> 11) & 31) * 255 / 31;
            L.pal[i * 4 + 1] = ((v >> 5) & 63) * 255 / 63;
            L.pal[i * 4 + 2] = (v & 31) * 255 / 31;
            L.pal[i * 4 + 3] = 255;
        }
        off += 512;
    } else {
        for (int i = 0; i < 256; i++) { L.pal[i * 4] = L.pal[i * 4 + 1] = L.pal[i * 4 + 2] = i; L.pal[i * 4 + 3] = 255; }
    }
    if ((size_t)n < off + (size_t)L.nframes * 8) return false;
    L.data.resize((size_t)L.nframes * W * H);
    for (int i = 0; i < L.nframes; i++) {
        uint32_t o = u32(off + i * 8), sz = u32(off + i * 8 + 4);
        if (sz != (uint32_t)(W * H) || (size_t)o + sz > (size_t)n) return false;
        memcpy(&L.data[(size_t)i * W * H], &b[o], sz);
    }
    uint8_t mx = 1;
    for (uint8_t v : L.data) mx = std::max(mx, v);
    L.ncol = mx + 1;   // palette cycling rotates within the colours the loop actually uses
    return true;
}

static bool write_loop(const std::string& path, const Loop& L) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    uint8_t h[20] = {0};
    memcpy(h, "LOOP", 4);
    h[4] = 1;
    h[8] = W & 255; h[9] = W >> 8; h[10] = H & 255; h[11] = H >> 8;
    h[12] = (uint8_t)L.fps;
    h[13] = (L.pingpong ? 1 : 0) | 2;
    h[14] = L.nframes & 255; h[15] = L.nframes >> 8;
    h[16] = L.beats & 255; h[17] = L.beats >> 8;
    fwrite(h, 1, 20, f);
    uint8_t pal[512];
    for (int i = 0; i < 256; i++) {
        int r = L.pal[i * 4], g = L.pal[i * 4 + 1], b = L.pal[i * 4 + 2];
        int v = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
        pal[2 * i] = v & 255; pal[2 * i + 1] = v >> 8;
    }
    fwrite(pal, 1, 512, f);
    uint32_t base = 20 + 512 + (uint32_t)L.nframes * 8;
    for (int i = 0; i < L.nframes; i++) {
        uint32_t e[2] = { base + (uint32_t)i * W * H, (uint32_t)(W * H) };
        fwrite(e, 4, 2, f);
    }
    fwrite(L.data.data(), 1, L.data.size(), f);
    fclose(f);
    return true;
}

static void hsv(float h, float s, float v, uint8_t* o) {
    h -= floorf(h);
    int i = (int)(h * 6);
    float f = h * 6 - i, p = v * (1 - s), q = v * (1 - f * s), t = v * (1 - (1 - f) * s), r, g, b;
    switch (i % 6) {
        case 0: r = v; g = t; b = p; break;
        case 1: r = q; g = v; b = p; break;
        case 2: r = p; g = v; b = t; break;
        case 3: r = p; g = q; b = v; break;
        case 4: r = t; g = p; b = v; break;
        default: r = v; g = p; b = q; break;
    }
    o[0] = (uint8_t)(r * 255); o[1] = (uint8_t)(g * 255); o[2] = (uint8_t)(b * 255); o[3] = 255;
}

static void make_synth(int kind, Loop& L) {
    static const char* names[] = { "plasma", "bars", "checker", "rings" };
    L.name = names[kind];
    L.fps = 15; L.beats = 4; L.nframes = 32; L.pingpong = false;
    for (int i = 0; i < 256; i++) hsv(i / 256.0f + kind * 0.25f, 0.9f, 1.0f, &L.pal[i * 4]);
    L.data.resize((size_t)L.nframes * W * H);
    for (int f = 0; f < L.nframes; f++) {
        uint8_t* p = &L.data[(size_t)f * W * H];
        float t = 6.2831853f * f / L.nframes;
        int s = (int)(f * 1.25f);
        for (int y = 0; y < H; y++)
            for (int x = 0; x < W; x++) {
                int v;
                switch (kind) {
                    case 0: v = (int)(127.5f + 127.5f * (sinf(x * 0.045f + t) + sinf(y * 0.06f + 2 * t) + sinf((x + y) * 0.03f + t)) / 3.0f); break;
                    case 1: v = (((x + s) / 20) % 2) ? 128 : 0; break;
                    case 2: v = (((x + s) / 20 + (y + s) / 20) & 1) ? 192 : 64; break;
                    default: { float dx = x - W / 2, dy = y - H / 2; v = ((int)(sqrtf(dx * dx + dy * dy) * 2.0f) - f * 8) & 255; }
                }
                p[y * W + x] = (uint8_t)v;
            }
    }
}

static const int TW = 58, TH = 32;
static void thumb_from_rgb(const uint8_t* rgb, std::vector<uint16_t>& out) {
    out.assign(TW * TH, 0);
    for (int ty = 0; ty < TH; ty++)
        for (int tx = 0; tx < TW; tx++) {
            int x0 = tx * W / TW, x1 = std::max(x0 + 1, (tx + 1) * W / TW), y0 = ty * H / TH, y1 = std::max(y0 + 1, (ty + 1) * H / TH);
            int r = 0, g = 0, b = 0, n = 0;
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) { const uint8_t* p = rgb + (y * W + x) * 3; r += p[0]; g += p[1]; b += p[2]; n++; }
            out[ty * TW + tx] = (uint16_t)((((r / n) & 0xF8) << 8) | (((g / n) & 0xFC) << 3) | ((b / n) >> 3));
        }
}
static void make_thumb(Loop& L) {
    if (L.is_camera || L.nframes < 1 || L.data.empty()) return;
    std::vector<uint8_t> rgb((size_t)W * H * 3);
    const uint8_t* fr = &L.data[(size_t)(L.nframes / 3) * W * H];   // a frame a third of the way in
    for (int i = 0; i < W * H; i++) { const uint8_t* c = &L.pal[fr[i] * 4]; rgb[i * 3] = c[0]; rgb[i * 3 + 1] = c[1]; rgb[i * 3 + 2] = c[2]; }
    thumb_from_rgb(rgb.data(), L.thumb);
}

// ---------------------------------------------------------------- LCD (fbdev)

struct LCD {
    int fd = -1;
    uint8_t* map = nullptr;
    size_t len = 0;
    int w = 0, h = 0, stride = 0, rot = 0;
    bool bgr = false, ok = false;
};

static void lcd_open(LCD& l, const char* path, int rot_override) {
    l.fd = open(path, O_RDWR);
    if (l.fd < 0) { perror(path); return; }
    fb_var_screeninfo v; fb_fix_screeninfo f;
    if (ioctl(l.fd, FBIOGET_VSCREENINFO, &v) || ioctl(l.fd, FBIOGET_FSCREENINFO, &f)) { perror("fb ioctl"); return; }
    printf("LCD %s: %ux%u (virtual %ux%u) %u bpp, stride %u, r%u/g%u/b%u offsets\n", path, v.xres, v.yres,
           v.xres_virtual, v.yres_virtual, v.bits_per_pixel, f.line_length, v.red.offset, v.green.offset, v.blue.offset);
    if (v.bits_per_pixel != 16) { fprintf(stderr, "LCD: only 16 bpp supported\n"); return; }
    l.w = v.xres; l.h = v.yres; l.stride = f.line_length; l.len = f.smem_len;
    l.rot = rot_override >= 0 ? rot_override : ((l.w == 170 && l.h == 320) ? 90 : 0);
    bool land = (l.rot == 0 || l.rot == 180);
    if ((land && (l.w < 320 || l.h < 170)) || (!land && (l.w < 170 || l.h < 320))) {
        fprintf(stderr, "LCD: size %dx%d does not fit rotation %d\n", l.w, l.h, l.rot);
        return;
    }
    l.map = (uint8_t*)mmap(nullptr, l.len, PROT_READ | PROT_WRITE, MAP_SHARED, l.fd, 0);
    if (l.map == MAP_FAILED) { perror("fb mmap"); l.map = nullptr; return; }
    l.ok = true;
    printf("LCD rotation %d\n", l.rot);
}

static inline uint16_t rgb565(int r, int g, int b) { return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3)); }

// px: 320x170 RGB565, top row first
static void lcd_put(LCD& l, const uint16_t* px) {
    for (int sy = 0; sy < 170; sy++) {
        const uint16_t* row = px + sy * 320;
        if (l.rot == 0 && !l.bgr) { memcpy(l.map + (size_t)sy * l.stride, row, 640); continue; }
        for (int sx = 0; sx < 320; sx++) {
            uint16_t v = row[sx];
            if (l.bgr) v = (uint16_t)(((v & 31) << 11) | (v & 0x7E0) | (v >> 11));
            int dx, dy;
            switch (l.rot) {
                case 90: dx = 169 - sy; dy = sx; break;
                case 180: dx = 319 - sx; dy = 169 - sy; break;
                case 270: dx = sy; dy = 319 - sx; break;
                default: dx = sx; dy = sy; break;
            }
            *(uint16_t*)(l.map + (size_t)dy * l.stride + dx * 2) = v;
        }
    }
}

// glReadPixels RGBA output (rows bottom-first, 320x180) to a cropped 320x170 top-first RGB565 image (rows 5..174)
static void rgba_to_top(const uint8_t* rgba, uint16_t* out) {
    for (int y = 0; y < 170; y++) {
        const uint8_t* row = rgba + (size_t)((H - 1) - (y + 5)) * W * 4;
        for (int x = 0; x < 320; x++) out[y * 320 + x] = rgb565(row[x * 4], row[x * 4 + 1], row[x * 4 + 2]);
    }
}

static int tty_fd = -1, kb_saved = -1;
static void tty_graphics(bool on) {
    if (on) {
        tty_fd = open("/dev/tty0", O_RDWR);
        if (tty_fd >= 0) {
            ioctl(tty_fd, KDSETMODE, KD_GRAPHICS);
            // stop key presses reaching the text console (no echo, no redraw); SDL reads the keyboard from evdev
            if (ioctl(tty_fd, KDGKBMODE, &kb_saved) == 0) ioctl(tty_fd, KDSKBMODE, K_OFF); else kb_saved = -1;
        }
    } else if (tty_fd >= 0) {
        if (kb_saved >= 0) ioctl(tty_fd, KDSKBMODE, kb_saved);
        ioctl(tty_fd, KDSETMODE, KD_TEXT);
        close(tty_fd);
        tty_fd = -1;
    }
}

// Detach the framebuffer text console from the LCD while the app runs (needs root); reattached on exit.
static std::vector<std::string> unbound_vtcons;
static void fbcon_unbind(bool unbind) {
    if (unbind) {
        for (int i = 0; i < 16; i++) {
            char p[128];
            snprintf(p, sizeof p, "/sys/class/vtconsole/vtcon%d/name", i);
            std::ifstream f(p);
            std::string name;
            std::getline(f, name);
            if (name.find("frame buffer") == std::string::npos) continue;
            snprintf(p, sizeof p, "/sys/class/vtconsole/vtcon%d/bind", i);
            std::ofstream b(p);
            if (b) { b << "0"; b.flush(); unbound_vtcons.push_back(p); printf("unbound framebuffer console (%s)\n", p); }
            else fprintf(stderr, "could not unbind %s (run as root)\n", p);
        }
    } else {
        for (auto& p : unbound_vtcons) { std::ofstream b(p); b << "1"; }
        unbound_vtcons.clear();
    }
}

// ---------------------------------------------------------------- evdev keyboard (headless mode)

struct Evdev {
    std::vector<int> fds;
    int mods = 0;   // bit 0 shift, bit 1 ctrl, bit 2 alt
};

// pass -1: a path the shell or the user named, trusted once it looks like a keyboard. 0: the built-in tca8418c or a USB keyboard.
// 1: lenient fallback that still skips the HDMI, CEC, IR and GPIO input devices.
static bool evdev_try(Evdev& e, const char* path, bool /*grab*/, int pass) {
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        if (errno == EACCES) fprintf(stderr, "cannot open %s: permission denied (run as root, or add the user to the input group)\n", path);
        return false;
    }
    unsigned long bits[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))];
    memset(bits, 0, sizeof bits);
    auto has = [&](int k) { return (bits[k / (8 * sizeof(long))] >> (k % (8 * sizeof(long)))) & 1; };
    char name[128] = "";
    ioctl(fd, EVIOCGNAME(sizeof name), name);
    struct input_id id;
    memset(&id, 0, sizeof id);
    ioctl(fd, EVIOCGID, &id);
    std::string nm = name;
    for (auto& ch : nm) ch = (char)tolower((unsigned char)ch);
    bool keyboard = ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) >= 0 && has(KEY_A) && has(KEY_ENTER) && has(KEY_SPACE);
    bool ok = false;
    if (keyboard) {
        if (pass < 0) ok = true;
        else if (pass == 0) ok = nm == "tca8418c" || id.bustype == BUS_USB;
        else ok = nm.find("hdmi") == std::string::npos && nm.find("cec") == std::string::npos && nm.find("ir") == std::string::npos && nm.find("gpio") == std::string::npos;
    }
    if (!ok) { close(fd); return false; }
    printf("keyboard: %s (%s), OS-managed input\n", name, path);
    e.fds.push_back(fd);
    return true;
}

static void evdev_open(Evdev& e, const std::string& forced, bool grab) {
    // The shell names the keyboard in the environment, and /dev/input/cardputer-zero-internal is the stable node on the device.
    std::vector<std::string> pref;
    if (!forced.empty()) pref.push_back(forced);
    for (const char* var : { "APPLAUNCH_LINUX_KEYBOARD_DEVICE", "LV_LINUX_KEYBOARD_DEVICE" })
        if (const char* v = getenv(var)) if (*v) pref.push_back(v);
    pref.push_back("/dev/input/cardputer-zero-internal");
    for (auto& p : pref) if (evdev_try(e, p.c_str(), grab, -1)) return;
    if (!forced.empty()) return;
    // No scanning arbitrary event devices inside the Gh0st sandbox.
    // The shell-provided and stable Cardputer nodes above are authoritative.
}

// ---------------------------------------------------------------- key map: evdev codes to actions

enum { M_SHIFT = 1, M_CTRL = 2, M_ALT = 4, M_FN = 8, M_SYM = 16 };
enum Act { A_NONE, A_SCENE, A_SCENE_GO, A_SCENE_SAVE, A_CLIP, A_LAYER, A_LAYER_NEXT, A_LAYER_PREV, A_BANK_NEXT, A_BANK_PREV,
           A_OPACITY_UP, A_OPACITY_DOWN, A_MUTE_LAYER, A_SOLO_LAYER, A_SOLO_RESTORE, A_BLEND, A_FX, A_FX_BACK, A_FX_RESET, A_FEEDBACK, A_SCAN, A_COMMIT, A_COMMIT_NOW,
           A_CLEAR_STAGED, A_TAP, A_VIEW_NEXT, A_PREVIEW_FULL, A_PANIC, A_BLACKOUT, A_TRANS_TYPE, A_TRANS_LEN, A_RESYNC,
           A_MIX_TOGGLE, A_MIX_PREV, A_MIX_NEXT, A_BPM, A_BRIGHTNESS, A_LCD_RATE, A_RELOAD, A_QUIT, A_BACK, A_VIEW_GUIDE, A_CAMERA, A_VIEW_SYSTEM, A_CLIP2, A_CLIP3, A_RANDOM_LAYER, A_RANDOM_FX, A_RANDOM_ALL, A_CUE_LIVE, A_CUE_DISPLAY };
struct Binding { Act act = A_NONE; double arg = 0; };
typedef std::map<std::pair<int, int>, Binding> KeyMap;

static const struct { const char* name; Act act; } ACT_NAMES[] = {
    { "scene", A_SCENE }, { "scene_go", A_SCENE_GO }, { "scene_save", A_SCENE_SAVE }, { "clip", A_CLIP }, { "layer", A_LAYER },
    { "layer_next", A_LAYER_NEXT }, { "layer_prev", A_LAYER_PREV }, { "bank_next", A_BANK_NEXT }, { "bank_prev", A_BANK_PREV },
    { "opacity_up", A_OPACITY_UP }, { "opacity_down", A_OPACITY_DOWN }, { "mute_layer", A_MUTE_LAYER }, { "solo_layer", A_SOLO_LAYER }, { "solo_restore", A_SOLO_RESTORE }, { "blend", A_BLEND },
    { "fx", A_FX }, { "fx_back", A_FX_BACK }, { "fx_reset", A_FX_RESET }, { "feedback", A_FEEDBACK }, { "scan", A_SCAN }, { "commit", A_COMMIT },
    { "commit_now", A_COMMIT_NOW }, { "clear_staged", A_CLEAR_STAGED }, { "tap", A_TAP }, { "view_next", A_VIEW_NEXT },
    { "preview_full", A_PREVIEW_FULL }, { "panic", A_PANIC }, { "blackout", A_BLACKOUT }, { "transition_type", A_TRANS_TYPE },
    { "transition_len", A_TRANS_LEN }, { "resync", A_RESYNC }, { "mix_toggle", A_MIX_TOGGLE }, { "mix_prev", A_MIX_PREV },
    { "mix_next", A_MIX_NEXT }, { "bpm", A_BPM }, { "brightness", A_BRIGHTNESS }, { "lcd_rate", A_LCD_RATE },
    { "reload_keymap", A_RELOAD }, { "quit", A_QUIT }, { "back", A_BACK }, { "view_guide", A_VIEW_GUIDE }, { "camera", A_CAMERA }, { "view_system", A_VIEW_SYSTEM }, { "clip2", A_CLIP2 }, { "clip3", A_CLIP3 },
    { "cue_live", A_CUE_LIVE }, { "cue_display", A_CUE_DISPLAY },
    { "random_layer", A_RANDOM_LAYER }, { "random_fx", A_RANDOM_FX }, { "random_all", A_RANDOM_ALL },
};
static const char* FX_NAMES[11] = { "dither", "pixelate", "chroma", "cycle", "tint", "kaleido", "glitch", "key", "invert", "posterize", "strobe" };

static const struct { const char* name; int code; } KEY_NAMES[] = {
    { "esc", 1 }, { "minus", 12 }, { "equal", 13 }, { "backspace", 14 }, { "tab", 15 }, { "leftbrace", 26 }, { "rightbrace", 27 },
    { "enter", 28 }, { "semicolon", 39 }, { "apostrophe", 40 }, { "grave", 41 }, { "backslash", 43 }, { "comma", 51 },
    { "dot", 52 }, { "slash", 53 }, { "kpasterisk", 55 }, { "space", 57 }, { "f1", 59 }, { "f2", 60 }, { "f3", 61 }, { "f4", 62 },
    { "f5", 63 }, { "f6", 64 }, { "f7", 65 }, { "f8", 66 }, { "f9", 67 }, { "f10", 68 }, { "numlock", 69 }, { "scrolllock", 70 },
    { "kp7", 71 }, { "kp8", 72 }, { "kp9", 73 }, { "kpminus", 74 }, { "kp4", 75 }, { "kp5", 76 }, { "kp6", 77 }, { "kpplus", 78 },
    { "kp1", 79 }, { "kp2", 80 }, { "kp3", 81 }, { "kp0", 82 }, { "kpdot", 83 }, { "f11", 87 }, { "f12", 88 }, { "sysrq", 99 },
    { "home", 102 }, { "up", 103 }, { "pageup", 104 }, { "left", 105 }, { "right", 106 }, { "end", 107 }, { "down", 108 },
    { "pagedown", 109 }, { "insert", 110 }, { "delete", 111 }, { "mute", 113 }, { "volumedown", 114 }, { "volumeup", 115 },
    { "help", 138 }, { "nextsong", 163 }, { "playpause", 164 }, { "previoussong", 165 }, { "brightnessdown", 224 },
    { "brightnessup", 225 }, { "zenkakuhankaku", 85 }, { "102nd", 86 }, { "ro", 89 }, { "katakana", 90 }, { "hiragana", 91 },
    { "henkan", 92 }, { "katakanahiragana", 93 }, { "muhenkan", 94 },
};

static int key_code(const std::string& n) {
    static const char* rows[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
    static const int base[3] = { 16, 30, 44 };
    if (n.size() == 1) {
        for (int r = 0; r < 3; r++) {
            const char* p = strchr(rows[r], n[0]);
            if (p && *p) return base[r] + (int)(p - rows[r]);
        }
        if (n[0] >= '1' && n[0] <= '9') return 2 + (n[0] - '1');
        if (n[0] == '0') return 11;
    }
    for (auto& k : KEY_NAMES) if (n == k.name) return k.code;
    if (n.rfind("code", 0) == 0) return atoi(n.c_str() + 4);
    return 0;
}

static std::string key_name(int c) {
    static const char* rows[3] = { "qwertyuiop", "asdfghjkl", "zxcvbnm" };
    static const int base[3] = { 16, 30, 44 };
    for (int r = 0; r < 3; r++) if (c >= base[r] && c < base[r] + (int)strlen(rows[r])) return std::string(1, rows[r][c - base[r]]);
    if (c >= 2 && c <= 10) return std::string(1, (char)('1' + c - 2));
    if (c == 11) return "0";
    for (auto& k : KEY_NAMES) if (c == k.code) return k.name;
    return "code" + std::to_string(c);
}

// keys the layers produce are named by what they produce, so a held Fn or Sym is dropped from their modifiers
static bool layer_only(int c) {
    if (c == 1 || c == 14 || c == 15 || c == 28 || c == 57) return false;
    if (c >= 2 && c <= 11) return false;
    if (c >= 16 && c <= 25) return false;
    if (c >= 30 && c <= 38) return false;
    if (c >= 44 && c <= 50) return false;
    return true;
}

static int mod_bit(int c) {
    switch (c) {
        case 42: case 54: return M_SHIFT;
        case 29: case 97: return M_CTRL;
        case 56: case 100: return M_ALT;
        case 389: return M_FN;     // the fn key arrives as an ordinary key (KEY_DVD)
        case 383: return M_SYM;    // and so does sym (KEY_CD)
        default: return 0;
    }
}

static std::string trim_str(const std::string& t) {
    size_t a = t.find_first_not_of(" \t\r\n"), b = t.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : t.substr(a, b - a + 1);
}

static bool parse_keyspec(const std::string& spec, int& code, int& mods) {
    std::string t = spec;
    for (auto& ch : t) ch = (char)tolower((unsigned char)ch);
    mods = 0;
    std::vector<std::string> parts;
    size_t p = 0;
    while (true) {
        size_t q = t.find('+', p);
        if (q == std::string::npos || q == t.size() - 1) { parts.push_back(trim_str(t.substr(p))); break; }
        parts.push_back(trim_str(t.substr(p, q - p)));
        p = q + 1;
    }
    for (size_t i = 0; i + 1 < parts.size(); i++) {
        if (parts[i] == "shift") mods |= M_SHIFT;
        else if (parts[i] == "ctrl" || parts[i] == "control") mods |= M_CTRL;
        else if (parts[i] == "alt") mods |= M_ALT;
        else if (parts[i] == "fn") mods |= M_FN;
        else if (parts[i] == "sym") mods |= M_SYM;
        else return false;
    }
    code = key_code(parts.back());
    if (code <= 0) return false;
    if (layer_only(code)) mods &= ~(M_FN | M_SYM);
    return true;
}

static bool parse_action(const std::string& name, const std::string& arg, Binding& b) {
    for (auto& a : ACT_NAMES) {
        if (name != a.name) continue;
        b.act = a.act;
        if (a.act == A_FX || a.act == A_FX_BACK) {
            for (int i = 0; i < 11; i++) if (arg == FX_NAMES[i]) { b.arg = i; return true; }
            return false;
        }
        b.arg = arg.empty() ? 0 : atof(arg.c_str());
        return true;
    }
    return false;
}

struct GuideEntry { int code, mods; std::string act, arg; };
static KeyMap parse_keymap(const std::string& text, std::vector<std::string>& warn, std::vector<GuideEntry>* order = nullptr) {
    KeyMap m;
    std::istringstream in(text);
    std::string line;
    int ln = 0;
    while (std::getline(in, line)) {
        ln++;
        size_t h = line.find('#');
        if (h != std::string::npos) line.resize(h);
        line = trim_str(line);
        if (line.empty()) continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) { warn.push_back("line " + std::to_string(ln) + ": expected KEY = action"); continue; }
        int code = 0, mods = 0;
        if (!parse_keyspec(trim_str(line.substr(0, eq)), code, mods)) { warn.push_back("line " + std::to_string(ln) + ": unknown key '" + trim_str(line.substr(0, eq)) + "'"); continue; }
        std::istringstream rs(trim_str(line.substr(eq + 1)));
        std::string an, arg;
        rs >> an >> arg;
        Binding b;
        if (!parse_action(an, arg, b)) { warn.push_back("line " + std::to_string(ln) + ": unknown action or argument '" + an + " " + arg + "'"); continue; }
        m[{ code, mods }] = b;
        if (order) order->push_back({ code, mods, an, arg });
    }
    return m;
}


// Which physical key produces a layered code. layer 1 = Fn, layer 2 = Sym; phys is the base-layer code of the key to press.
static const struct { int code, layer, phys; } LAYER_KEYS[] = {
    { 59, 1, 2 }, { 60, 1, 3 }, { 61, 1, 4 }, { 62, 1, 5 }, { 63, 1, 6 }, { 64, 1, 7 }, { 65, 1, 8 }, { 66, 1, 9 }, { 67, 1, 10 },
    { 68, 1, 11 }, { 87, 1, 24 }, { 88, 1, 25 }, { 111, 1, 14 }, { 164, 1, 16 }, { 165, 1, 17 }, { 163, 1, 18 }, { 224, 1, 22 },
    { 225, 1, 23 }, { 113, 1, 30 }, { 114, 1, 31 }, { 115, 1, 32 }, { 103, 1, 33 }, { 138, 1, 35 }, { 99, 1, 36 }, { 102, 1, 37 },
    { 104, 1, 38 }, { 105, 1, 44 }, { 108, 1, 45 }, { 106, 1, 46 }, { 110, 1, 48 }, { 107, 1, 49 }, { 109, 1, 50 },
    { 26, 2, 2 }, { 27, 2, 3 }, { 39, 2, 4 }, { 40, 2, 5 }, { 41, 2, 6 }, { 43, 2, 7 }, { 51, 2, 8 }, { 52, 2, 9 }, { 53, 2, 10 },
    { 94, 2, 11 }, { 55, 2, 16 }, { 69, 2, 17 }, { 70, 2, 18 }, { 71, 2, 19 }, { 72, 2, 20 }, { 73, 2, 21 }, { 74, 2, 22 },
    { 75, 2, 23 }, { 76, 2, 24 }, { 77, 2, 25 }, { 79, 2, 30 }, { 80, 2, 31 }, { 81, 2, 32 }, { 82, 2, 34 }, { 83, 2, 35 },
    { 85, 2, 36 }, { 86, 2, 37 }, { 89, 2, 38 }, { 90, 2, 47 }, { 91, 2, 48 }, { 92, 2, 49 }, { 93, 2, 50 },
};

static int layer_of(int code, int* phys) {
    for (auto& k : LAYER_KEYS) if (k.code == code) { if (phys) *phys = k.phys; return k.layer; }
    if (phys) *phys = code;
    return 0;
}

static std::string upper_str(std::string t) {
    for (auto& c : t) c = (char)toupper((unsigned char)c);
    return t;
}

// Compact guide lines ("label<TAB>action") grouped by layer, runs of neighbouring keys with the same action merged.
static std::vector<std::string> build_guide(const std::vector<GuideEntry>& es) {
    struct Group { int sec, mods, first, last, pfirst, plast; std::string act; std::vector<std::string> args; };
    std::vector<Group> gs;
    auto section = [](const GuideEntry& e) {
        const std::string k = upper_str(key_name(e.code));
        if (e.mods & (M_CTRL | M_ALT | M_FN | M_SYM)) return 7;
        bool shift = (e.mods & M_SHIFT) != 0;
        if (k.size() != 1) return 7;
        if (std::string("1234567890").find(k) != std::string::npos) return shift ? 1 : 0;
        if (std::string("QWERTYUIOP").find(k) != std::string::npos) return shift ? 3 : 2;
        if (std::string("ASDFGHJKL").find(k) != std::string::npos) return 4;
        if (std::string("ZXCVBNM").find(k) != std::string::npos) return shift ? 6 : 5;
        return 7;
    };
    std::vector<GuideEntry> ordered = es;
    std::stable_sort(ordered.begin(), ordered.end(), [&](const GuideEntry& a, const GuideEntry& b) {
        return section(a) < section(b);
    });
    for (auto& e : ordered) {
        int phys = 0, layer = layer_of(e.code, &phys);
        int sec = section(e);
        if (!gs.empty()) {
            Group& g = gs.back();
            if (g.sec == sec && g.mods == e.mods && g.act == e.act && e.code == g.last + 1 && phys == g.plast + 1) {
                g.last = e.code; g.plast = phys; g.args.push_back(e.arg);
                continue;
            }
        }
        gs.push_back({ sec, e.mods, e.code, e.code, phys, phys, e.act, { e.arg } });
    }
    static const char* titles[8] = { "= SCENES =", "= SHIFT SCENES =", "= CLIPS =", "= SHIFT CLIPS =", "= A-L CONTROLS =", "= Z-M EFFECTS =", "= SHIFT EFFECTS =", "= OTHER / MODIFIERS =" };
    std::vector<std::string> out;
    for (int sec = 0; sec < 8; sec++) {
        bool any = false;
        for (auto& g : gs) {
            if (g.sec != sec) continue;
            if (!any) { out.push_back(titles[sec]); any = true; }
            std::string pre;
            if (g.mods & M_CTRL) pre += "CTRL+";
            if (g.mods & M_SHIFT) pre += "SHIFT+";
            if (g.mods & M_ALT) pre += "ALT+";
            int layer = layer_of(g.first, nullptr);
            if (layer == 1) pre += "FN+"; else if (layer == 2) pre += "SYM+"; else if (g.mods & M_FN) pre += "FN+"; else if (g.mods & M_SYM) pre += "SYM+";
            std::string a = upper_str(key_name(g.pfirst)), z = upper_str(key_name(g.plast));
            std::string label = pre + a;
            if (g.plast != g.pfirst) {
                bool letters = a.size() == 1 && z.size() == 1 && isalpha((unsigned char)a[0]);
                if (letters && g.plast - g.pfirst == 1) {
                    label = pre + a + "/" + z;
                } else if (letters && g.plast - g.pfirst <= 3) {
                    label = pre;
                    for (int c = g.pfirst; c <= g.plast; c++) label += upper_str(key_name(c));
                } else {
                    label += "-" + z;
                }
            }
            std::string args;
            if (g.args.size() == 1) {
                args = g.args[0];
            } else {
                bool numeric = true, step1 = true;
                for (size_t i = 0; i < g.args.size(); i++) {
                    char* end = nullptr;
                    double v = strtod(g.args[i].c_str(), &end);
                    if (g.args[i].empty() || *end) numeric = false;
                    else if (i > 0 && fabs(v - strtod(g.args[i - 1].c_str(), nullptr) - 1) > 1e-9) step1 = false;
                }
                if (g.args.size() <= 5 && !(numeric && step1)) { for (size_t i = 0; i < g.args.size(); i++) args += (i ? "/" : "") + g.args[i]; }
                else args = g.args.front() + "-" + g.args.back();
            }
            static const struct { const char* from; const char* to; } SHORT[] = {
                { "transition_type", "trans type" }, { "transition_len", "trans len" }, { "preview_full", "full preview" },
                { "scan", "scanlines" }, { "solo_restore", "restore mix" }, { "solo_layer", "solo" },
                { "reload_keymap", "reload map" }, { "scene_save", "save scene" }, { "scene_go", "go scene" },
            };
            std::string act = g.act;
            for (auto& sh : SHORT) if (act == sh.from) act = sh.to;
            for (auto& c : act) if (c == '_') c = ' ';
            if ((g.act == "fx" || g.act == "fx_back") && g.args.size() > 1) args = upper_str(g.args.front().substr(0, 3) + "-" + g.args.back().substr(0, 3));
            std::string line = label + "\t" + act + (args.empty() ? "" : " " + args);
            if (line.size() > 27) {
                // Keep action names visible, especially SCANLINES and RESTORE MIX.
                const size_t available = label.size() < 26 ? 27 - label.size() - 1 : 0;
                std::string detail = act + (args.empty() ? "" : " " + args);
                if (detail.size() > available) detail.resize(available);
                line = label + " " + detail;
            }
            out.push_back(upper_str(line));
        }
    }
    return out;
}

static const char* DEFAULT_KEYMAP = R"KM(# keymap version 11
# vjZero key map. One binding per line:   [ctrl+][shift+][alt+][fn+][sym+]KEY = action [argument]
# Base keys (digits, letters, esc, tab, enter, backspace, space): add fn+ or sym+ to bind them while Fn or Sym is held.
# Keys that only exist through a keyboard layer (F1-F12, arrows, media, home/end/page keys, punctuation, keypad)
# are named by what they produce, so Fn+1 is just f1 and Fn+F is just up.
# gh0st OS keeps these for itself, so they are not bound here: Fn+K (app switcher), the brightness, volume and mute keys
# (Fn+U I A S D), and holding Esc (quit).
# Actions: camera, scene N, scene_go N, scene_save N, clip N, clip2 N, clip3 N, layer N, layer_next, layer_prev,
#   bank_next, bank_prev, opacity_up, opacity_down, mute_layer, blend, fx NAME, fx_back NAME, fx_reset, feedback, scan, commit,
#   commit_now, clear_staged, tap, view_next, view_system, view_guide, back, preview_full, panic, blackout,
#   transition_type 0-5, transition_len BEATS, resync, mix_toggle, mix_prev, mix_next, bpm DELTA, brightness DELTA,
#   lcd_rate, cue_live, cue_display, reload_keymap, random_layer, random_fx, random_all, quit
# clip N is slot N of the current bank, clip2 N the same slot of the next bank, clip3 N of the bank after that.
# fx names: dither pixelate chroma cycle tint kaleido glitch key invert posterize strobe. fx_reset resets selected layer.  Transition types: 0 cut, 1 dissolve, 2 dither, 3 pixelwipe, 4 flash, 5 glitch.
# Edit this file and press Ctrl+Tab to reload it while the app runs.

# scenes: digits stage 1-10; shift+digits stage 11-20; ctrl+digits save 1-10; ctrl+shift+digits save 11-20
1 = scene 1
2 = scene 2
3 = scene 3
4 = scene 4
5 = scene 5
6 = scene 6
7 = scene 7
8 = scene 8
9 = scene 9
0 = scene 10
shift+1 = scene 11
shift+2 = scene 12
shift+3 = scene 13
shift+4 = scene 14
shift+5 = scene 15
shift+6 = scene 16
shift+7 = scene 17
shift+8 = scene 18
shift+9 = scene 19
shift+0 = scene 20
ctrl+1 = scene_save 1
ctrl+2 = scene_save 2
ctrl+3 = scene_save 3
ctrl+4 = scene_save 4
ctrl+5 = scene_save 5
ctrl+6 = scene_save 6
ctrl+7 = scene_save 7
ctrl+8 = scene_save 8
ctrl+9 = scene_save 9
ctrl+0 = scene_save 10
ctrl+shift+1 = scene_save 11
ctrl+shift+2 = scene_save 12
ctrl+shift+3 = scene_save 13
ctrl+shift+4 = scene_save 14
ctrl+shift+5 = scene_save 15
ctrl+shift+6 = scene_save 16
ctrl+shift+7 = scene_save 17
ctrl+shift+8 = scene_save 18
ctrl+shift+9 = scene_save 19
ctrl+shift+0 = scene_save 20

# clips: Q-P trigger clip slots 1-10 on the active layer. Shift + Q-P reaches the next bank, Sym + Q-P the bank after
q = clip 1
w = clip 2
e = clip 3
r = clip 4
t = clip 5
y = clip 6
u = clip 7
i = clip 8
o = clip 9
p = clip 10
shift+q = clip2 1
shift+w = clip2 2
shift+e = clip2 3
shift+r = clip2 4
shift+t = clip2 5
shift+y = clip2 6
shift+u = clip2 7
shift+i = clip2 8
shift+o = clip2 9
shift+p = clip2 10
kpasterisk = clip3 1
numlock = clip3 2
scrolllock = clip3 3
kp7 = clip3 4
kp8 = clip3 5
kp9 = clip3 6
kpminus = clip3 7
kp4 = clip3 8
kp5 = clip3 9
kp6 = clip3 10

# A/S/D/F select four mixing layers; Shift+A/S/D/F solo, Shift+G restores the mix.
a = layer 1
s = layer 2
d = layer 3
f = layer 4
shift+a = solo_layer 1
shift+s = solo_layer 2
shift+d = solo_layer 3
shift+f = solo_layer 4

# G-L: layer and global controls, with immediate on-screen feedback.
g = mute_layer
h = blend
j = opacity_down
k = opacity_up
l = fx key
shift+g = solo_restore
shift+j = brightness -0.1
shift+k = brightness 0.1

# Z-M: primary effect bank, one effect per physical key.
z = fx dither
x = fx pixelate
c = fx chroma
v = fx cycle
b = fx tint
n = fx kaleido
m = fx glitch

# Shift+Z-M: second effects bank, matching Shift scenes and clips.
shift+z = fx key
shift+x = fx invert
shift+c = fx posterize
shift+v = fx strobe
shift+b = feedback
shift+n = scan
shift+m = fx_reset

# transport: Tab steps through layers, gallery and scenes; Fn+H through the key guide and settings; Esc goes back
enter = commit
shift+enter = commit_now
# staging: a digit loads a scene into the preview (the LCD shows it, the edit keys change it); Enter takes it live.
# Ctrl+Enter stages a copy of what is live to build the next look. Ctrl+F cycles how the preview is shown.
ctrl+enter = cue_live
ctrl+f = cue_display
space = tap
tab = view_next
# fn+tab reserved by gh0st OS for app switching
esc = back
ctrl+esc = panic
backspace = clear_staged

# Fn layer: arrows are Fn+F (up), Fn+Z (left), Fn+X (down), Fn+C (right). Up and down choose the layer, left and right the bank
up = layer_prev
down = layer_next
left = bank_prev
right = bank_next

# Fn + number row = F1-F12: transition type and length, downbeat re-sync
f1 = transition_type 0
f2 = transition_type 1
f3 = transition_type 2
f4 = transition_type 3
f5 = transition_type 4
f6 = transition_type 5
f7 = transition_len 1
f8 = transition_len 2
f9 = transition_len 4
f10 = transition_len 8
f11 = transition_len 16
f12 = resync

# Fn + Q W E (play/pause, previous, next): the mix
playpause = mix_toggle
previoussong = mix_prev
nextsong = mix_next

# Fn + L M: page up and down nudge the tempo (shift for bigger steps)
pageup = bpm 1
pagedown = bpm -1
shift+pageup = bpm 10
shift+pagedown = bpm -10

# Fn + H (help) key guide, like other Cardputer apps
help = view_system

# Fn + N (end) LCD refresh rate, Fn + B (insert) scanlines
end = lcd_rate
insert = scan

# Fn + G, V, R, T and Y have no layer meaning, so they are bound as held-Fn combinations
fn+g = feedback
fn+v = camera

# random combos: Fn+R a new clip and effects on the active layer, Fn+T new effects only, Fn+Y every layer
fn+r = random_layer
fn+t = random_fx
fn+y = random_all

ctrl+tab = reload_keymap
)KM";

// ---------------------------------------------------------------- settings file

struct Config {
    int lcd_div = -1, fps = -1, ui_dim = -1, scan = -1, trans = -1;
    double bpm = -1, bright = -1, trans_len = -1;
    int cam_mirror = -1, cam_full = -1, cam_orientation = -1;
    double splash = -1;
    int rand_fx = -1, rand_cam = -1, preview = -1;
    int hdmi = -1, hdmi_width = -1, hdmi_height = -1, hdmi_hz = -1;
    std::string cam_cmd;
    int slave_enabled = 0, slave_port = 8765;
    std::string slave_host;
};
static void cfg_load(const std::string& path, Config& c) {
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        size_t h = line.find('#');
        if (h != std::string::npos) line.resize(h);
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim_str(line.substr(0, eq)), raw = trim_str(line.substr(eq + 1));
        double v = atof(raw.c_str());
        if (k == "camera_cmd") { c.cam_cmd = raw; continue; }
        if (k == "slave_host") { c.slave_host = raw; continue; }
        if (k == "slave_enabled") { c.slave_enabled = raw == "1" ? 1 : 0; continue; }
        if (k == "slave_port") { c.slave_port = (int)v; continue; }
        if (k == "lcd_div") c.lcd_div = (int)v;
        else if (k == "fps") c.fps = (int)v;
        else if (k == "ui_dim") c.ui_dim = (int)v;
        else if (k == "scanlines") c.scan = (int)v;
        else if (k == "transition") c.trans = (int)v;
        else if (k == "transition_beats") c.trans_len = v;
        else if (k == "bpm") c.bpm = v;
        else if (k == "brightness") c.bright = v;
        else if (k == "camera_mirror") c.cam_mirror = (int)v;
        else if (k == "camera_orientation") c.cam_orientation = (int)v;
        else if (k == "splash") c.splash = v;
        else if (k == "random_effects") c.rand_fx = (int)v;
        else if (k == "random_camera") c.rand_cam = (int)v;
        else if (k == "preview") c.preview = (int)v;
        else if (k == "camera_full_range") c.cam_full = (int)v;
        else if (k == "hdmi") c.hdmi = (int)v;
        else if (k == "hdmi_width") c.hdmi_width = (int)v;
        else if (k == "hdmi_height") c.hdmi_height = (int)v;
        else if (k == "hdmi_hz") c.hdmi_hz = (int)v;
    }
}

// ---------------------------------------------------------------- camera: raw frames from a helper process

struct Camera {
    std::string cmd;
    int fmt = 1;                      // 0 = rgb24, 1 = yuv420 planar
    int orientation = 2; // 0 normal, 1 mirror horizontal, 2 rotate 180, 3 flip vertical
    bool mirror = false, full_range = false;
    std::thread th, stopper;
    std::mutex m;
    std::vector<uint8_t> rgb = std::vector<uint8_t>((size_t)W * H * 3);
    bool fresh = false;
    std::atomic<bool> running{ false }, failed{ false };
    pid_t pid = -1;
    int fd = -1;
    double failed_at = 0;

    void convert(const uint8_t* in, uint8_t* out) const {
        if (fmt == 0) {
            memcpy(out, in, (size_t)W * H * 3);
        } else {
            const uint8_t* Y = in;
            const uint8_t* U = in + W * H;
            const uint8_t* V = U + (W / 2) * (H / 2);
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x++) {
                    int yy = Y[y * W + x], u = U[(y / 2) * (W / 2) + x / 2] - 128, v = V[(y / 2) * (W / 2) + x / 2] - 128, r, g, b;
                    if (full_range) {
                        r = yy + ((359 * v) >> 8); g = yy - ((88 * u + 183 * v) >> 8); b = yy + ((454 * u) >> 8);
                    } else {
                        int c = yy - 16;
                        r = (298 * c + 409 * v + 128) >> 8; g = (298 * c - 100 * u - 208 * v + 128) >> 8; b = (298 * c + 516 * u + 128) >> 8;
                    }
                    uint8_t* o = out + (y * W + x) * 3;
                    o[0] = (uint8_t)std::max(0, std::min(255, r)); o[1] = (uint8_t)std::max(0, std::min(255, g)); o[2] = (uint8_t)std::max(0, std::min(255, b));
                }
        }
        int mode = orientation;
        if (mirror) mode ^= 1;
        if (mode != 0) {
            for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
                int xx = (mode == 1 || mode == 2) ? W - 1 - x : x;
                int yy = (mode == 2 || mode == 3) ? H - 1 - y : y;
                if (yy < y || (yy == y && xx <= x)) continue;
                for (int c = 0; c < 3; c++) std::swap(out[(y * W + x) * 3 + c], out[(yy * W + xx) * 3 + c]);
            }
        }
    }
    void loop() {
        size_t need = fmt == 0 ? (size_t)W * H * 3 : (size_t)W * H * 3 / 2;
        std::vector<uint8_t> in(need), out((size_t)W * H * 3);
        while (running) {
            size_t got = 0;
            while (got < need) {
                ssize_t r = read(fd, in.data() + got, need - got);
                if (r <= 0) { if (running.exchange(false)) { failed = true; failed_at = now_ms(); } return; }
                got += (size_t)r;
            }
            convert(in.data(), out.data());
            std::lock_guard<std::mutex> lk(m);
            rgb.swap(out);
            fresh = true;
        }
    }
    void start() {
        if (running) return;
        if (stopper.joinable()) stopper.join();
        if (th.joinable()) th.join();
        int pf[2];
        if (pipe(pf) != 0) return;
        pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            dup2(pf[1], 1);
            close(pf[0]); close(pf[1]);
            int nul = open("/dev/null", O_RDONLY);
            if (nul >= 0) { dup2(nul, 0); close(nul); }
            // Camera diagnostics inherit stderr; no unbounded log in app directory.
            std::string c = "exec " + cmd;
            execl("/bin/sh", "sh", "-c", c.c_str(), (char*)nullptr);
            _exit(127);
        }
        close(pf[1]);
        if (pid < 0) { close(pf[0]); return; }
        fd = pf[0];
        failed = false;
        running = true;
        th = std::thread([this]() { loop(); });
    }
    // The helper may be blocked writing to a full pipe, so ask it to end, then force it after a short grace period.
    void do_stop() {
        if (pid > 0) {
            kill(-pid, SIGTERM);
            kill(pid, SIGTERM);
            for (int i = 0; i < 30 && pid > 0; i++) {
                if (waitpid(pid, nullptr, WNOHANG) == pid) pid = -1;
                else usleep(10000);
            }
            if (pid > 0) { kill(-pid, SIGKILL); kill(pid, SIGKILL); waitpid(pid, nullptr, 0); pid = -1; }
        }
        if (th.joinable()) th.join();       // the pipe is at end of file now, so the reader returns
        if (fd >= 0) { close(fd); fd = -1; }
    }
    void stop() {
        running = false;
        if (stopper.joinable()) stopper.join();
        do_stop();
    }
    void stop_fast() {   // for a pause: the shell waits only 100 ms, and a stop would freeze a streaming camera
        running = false;
        if (stopper.joinable()) stopper.join();
        if (pid > 0) { kill(-pid, SIGKILL); kill(pid, SIGKILL); waitpid(pid, nullptr, 0); pid = -1; }
        if (th.joinable()) th.join();
        if (fd >= 0) { close(fd); fd = -1; }
    }
    void stop_async() {   // for the render loop: never stalls a frame
        running = false;
        if (stopper.joinable()) stopper.join();
        stopper = std::thread([this]() { do_stop(); });
    }
    bool take_frame(uint8_t* dst) {
        std::lock_guard<std::mutex> lk(m);
        if (!fresh) return false;
        memcpy(dst, rgb.data(), (size_t)W * H * 3);
        fresh = false;
        return true;
    }
};

// The CSI camera is read through rpicam-vid (libcamera-vid on older images). The 1640x1232 binned sensor mode keeps the full
// field of view; the ISP scales it down to 320x180.
static std::string default_camera_cmd() {
    static const char* dirs[] = { "/usr/bin", "/usr/local/bin", "/bin" };
    for (const char* tool : { "rpicam-vid", "libcamera-vid" })
        for (const char* d : dirs) {
            std::string p = std::string(d) + "/" + tool;
            if (access(p.c_str(), X_OK) == 0)
                return std::string(tool) + " -t 0 -n --codec yuv420 --width 320 --height 180 --framerate 30 --mode 1640:1232:8 --flush -o -";
        }
    return "";
}

// ---------------------------------------------------------------- GL

static const char* VS =
    "attribute vec2 a_pos;\n"
    "varying vec2 v_uv;\n"
    "uniform float u_flip;\n"
    "void main(){\n"
    "  v_uv = vec2(a_pos.x*0.5+0.5, mix(a_pos.y*0.5+0.5, 0.5-a_pos.y*0.5, u_flip));\n"
    "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

static const char* FS_LAYER =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_idx;\n"
    "uniform sampler2D u_pal;\n"
    "uniform float u_opacity;\n"
    "uniform float u_dither;\n"
    "uniform float u_time;\n"
    "uniform float u_pixel;\n"
    "uniform float u_chroma;\n"
    "uniform float u_cycle;\n"
    "uniform float u_ncol;\n"
    "uniform float u_mono;\n"
    "uniform vec3 u_tint;\n"
    "uniform float u_kal;\n"
    "uniform float u_glitch;\n"
    "uniform float u_key;\n"
    "uniform float u_invert;\n"
    "uniform float u_posterize;\n"
    "uniform float u_strobe;\n"
    "uniform float u_rgb;\n"
    "float b2(vec2 p){ return mod(2.0*p.x + 3.0*p.y, 4.0); }\n"
    "float bayer4(vec2 p){ return 4.0*b2(mod(p,2.0)) + b2(mod(floor(p*0.5),2.0)); }\n"
    "vec3 col(vec2 p){\n"
    "  if (u_rgb > 0.5) return texture2D(u_idx, p).rgb;\n"
    "  float i = floor(texture2D(u_idx, p).r * 255.0 + 0.5);\n"
    "  i = mod(i + floor(u_cycle), u_ncol);\n"
    "  return texture2D(u_pal, vec2((i+0.5)/256.0, 0.5)).rgb;\n"
    "}\n"
    "void main(){\n"
    "  vec2 uv = v_uv;\n"
    "  if (u_kal > 0.5) {\n"
    "    vec2 asp = vec2(1.7778, 1.0);\n"
    "    vec2 p = (uv - 0.5) * asp;\n"
    "    float a = atan(p.y, p.x);\n"
    "    float r = length(p);\n"
    "    float seg = 6.2831853 / u_kal;\n"
    "    a = abs(mod(a, seg) - 0.5*seg);\n"
    "    p = r * vec2(cos(a), sin(a));\n"
    "    uv = p / asp + 0.5;\n"
    "  }\n"
    "  if (u_glitch > 0.0) {\n"
    "    float row = floor(uv.y * 30.0);\n"
    "    float h = fract(sin(row*12.9898 + floor(u_time*12.0)*78.233) * 43758.5453);\n"
    "    if (h > 1.0 - 0.3*u_glitch) uv.x += (h - 0.5) * 0.25 * u_glitch;\n"
    "  }\n"
    "  if (u_pixel > 1.5) {\n"
    "    vec2 bsz = vec2(u_pixel) / vec2(320.0, 180.0);\n"
    "    uv = (floor(uv / bsz) + 0.5) * bsz;\n"
    "  }\n"
    "  vec3 c;\n"
    "  if (u_chroma > 0.5) {\n"
    "    float o = u_chroma / 320.0;\n"
    "    c = vec3(col(uv + vec2(o, 0.0)).r, col(uv).g, col(uv - vec2(o, 0.0)).b);\n"
    "  } else {\n"
    "    c = col(uv);\n"
    "  }\n"
    "  if (u_mono > 0.5) {\n"
    "    float l = dot(c, vec3(0.299, 0.587, 0.114));\n"
    "    c = vec3(l) * u_tint;\n"
    "  }\n"
    "  if (u_invert > 0.5) c = vec3(1.0) - c;\n"
    "  if (u_posterize > 1.5) c = floor(c * (u_posterize - 1.0) + 0.5) / (u_posterize - 1.0);\n"
    "  float al = u_opacity;\n"
    "  if (u_strobe > 0.5 && fract(u_time * u_strobe) >= 0.5) al = 0.0;\n"
    "  if (u_key > 0.0) {\n"
    "    float l = max(c.r, max(c.g, c.b));\n"
    "    al *= smoothstep(u_key, u_key + 0.08, l);\n"
    "  }\n"
    "  if (u_dither > 0.5) {\n"
    "    float t = (bayer4(floor(gl_FragCoord.xy)) + 0.5) / 16.0;\n"
    "    c = floor(c*3.0 + t) / 3.0;\n"
    "  }\n"
    "  gl_FragColor = vec4(c, al);\n"
    "}\n";

static const char* FS_SCREEN =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_tex;\n"
    "uniform float u_scan;\n"
    "uniform float u_srcH;\n"
    "uniform float u_bright;\n"
    "void main(){\n"
    "  vec3 c = texture2D(u_tex, v_uv).rgb;\n"
    "  if (u_scan > 0.5) {\n"
    "    float f = fract(v_uv.y * u_srcH);\n"
    "    c *= 0.7 + 1.2*f*(1.0-f);\n"
    "  }\n"
    "  c *= u_bright;\n"
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";

static const char* FS_FB =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_cur;\n"
    "uniform sampler2D u_prev;\n"
    "uniform float u_amt;\n"
    "uniform float u_zoom;\n"
    "void main(){\n"
    "  vec3 cur = texture2D(u_cur, v_uv).rgb;\n"
    "  vec3 prev = texture2D(u_prev, (v_uv - 0.5) * u_zoom + 0.5).rgb;\n"
    "  gl_FragColor = vec4(max(cur, prev * u_amt), 1.0);\n"
    "}\n";

static const char* FS_TRANS =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_a;\n"
    "uniform sampler2D u_b;\n"
    "uniform float u_p;\n"
    "uniform float u_mode;\n"
    "float b2(vec2 p){ return mod(2.0*p.x + 3.0*p.y, 4.0); }\n"
    "float bayer4(vec2 p){ return 4.0*b2(mod(p,2.0)) + b2(mod(floor(p*0.5),2.0)); }\n"
    "float hash(float n){ return fract(sin(n*12.9898) * 43758.5453); }\n"
    "void main(){\n"
    "  vec2 fc = floor(gl_FragCoord.xy);\n"
    "  vec3 a;\n"
    "  vec3 b;\n"
    "  vec3 c;\n"
    "  if (u_mode > 4.5) {\n"
    "    float band = floor(fc.y / 6.0);\n"
    "    float h = hash(band + floor(u_p * 9.0) * 17.0);\n"
    "    float amp = 0.12 * (1.0 - abs(2.0*u_p - 1.0));\n"
    "    vec2 uvs = vec2(v_uv.x + (h - 0.5) * amp, v_uv.y);\n"
    "    a = texture2D(u_a, uvs).rgb;\n"
    "    b = texture2D(u_b, uvs).rgb;\n"
    "    c = (h < u_p) ? b : a;\n"
    "  } else {\n"
    "    a = texture2D(u_a, v_uv).rgb;\n"
    "    b = texture2D(u_b, v_uv).rgb;\n"
    "    if (u_mode < 1.5) {\n"
    "      c = mix(a, b, u_p);\n"
    "    } else if (u_mode < 2.5) {\n"
    "      float t = (bayer4(fc) + 0.5) / 16.0;\n"
    "      c = (u_p > t) ? b : a;\n"
    "    } else if (u_mode < 3.5) {\n"
    "      vec2 bl = floor(fc / 8.0);\n"
    "      float thr = bl.x / 40.0 * 0.85 + hash(bl.x * 31.0 + bl.y * 7.0) * 0.15;\n"
    "      c = (u_p > thr) ? b : a;\n"
    "    } else {\n"
    "      float k = u_p * 2.0;\n"
    "      c = (u_p < 0.5) ? mix(a, vec3(1.0), k) : mix(vec3(1.0), b, k - 1.0);\n"
    "    }\n"
    "  }\n"
    "  gl_FragColor = vec4(c, 1.0);\n"
    "}\n";

static GLuint compile(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        fprintf(stderr, "shader compile error:\n%s\n", log);
        exit(1);
    }
    return s;
}

static GLuint link_prog(GLuint vs, GLuint fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "a_pos");
    glLinkProgram(p);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        fprintf(stderr, "link error:\n%s\n", log);
        exit(1);
    }
    return p;
}

static GLuint make_tex(int w, int h, GLenum fmt, const void* data) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, fmt, w, h, 0, fmt, GL_UNSIGNED_BYTE, data);
    return t;
}

// ---------------------------------------------------------------- main

// effect value tables (each layer stores an index into these)
static const float PIXEL_V[4] = { 1, 2, 4, 8 };
static const float CHROMA_V[4] = { 0, 1, 2, 4 };
static const float KAL_V[4] = { 0, 4, 6, 8 };
static const float GLITCH_V[4] = { 0, 0.3f, 0.6f, 1.0f };
static const float KEYOUT_V[4] = { 0, 0.05f, 0.15f, 0.3f };
static const float POSTERIZE_V[4] = { 0, 4, 6, 8 };
static const float STROBE_V[4] = { 0, 2, 4, 8 };
static const float FB_V[4] = { 0, 0.8f, 0.9f, 0.95f };
static const float TINT_V[5][3] = { { 1, 1, 1 }, { 0.25f, 1.0f, 0.35f }, { 1.0f, 0.65f, 0.12f }, { 0.3f, 0.9f, 1.0f }, { 1, 1, 1 } };
static const char* MONO_N[5] = { "off", "green", "amber", "cyan", "white" };

struct Layer {
    int clip = 0;
    float opacity = 1.0f;
    int blend = 0;               // 0 alpha, 1 add
    int last_frame = -1, last_clip = -1;
    GLuint idx = 0, pal = 0;
    int pixel = 0, chroma = 0, mono = 0, kal = 0, glitch = 0, key = 0, posterize = 0, strobe = 0;
    bool invert = false;
    bool cycle = false, dither = false;
};

// ---------------------------------------------------------------- scenes and mixes

struct Scene {
    bool valid = false;
    Layer l[NL];
    int fb = 0;
};
static const char* TRANS_N[6] = { "cut", "dissolve", "dither", "pixelwipe", "flash", "glitch" };
struct MixEntry { int scene = 0, bars = 4, mode = 1; double beats = 4; };

static void copy_params(Layer& d, const Layer& s) {
    d.clip = s.clip; d.opacity = s.opacity; d.blend = s.blend; d.pixel = s.pixel; d.chroma = s.chroma;
    d.mono = s.mono; d.kal = s.kal; d.glitch = s.glitch; d.key = s.key; d.cycle = s.cycle; d.dither = s.dither;
    d.invert = s.invert; d.posterize = s.posterize; d.strobe = s.strobe;
}

static bool save_scene(const std::string& path, const Scene& sc, const std::vector<Loop>& loops) {
    std::ofstream f(path);
    if (!f) return false;
    f << "fb " << sc.fb << "\n";
    for (int i = 0; i < NL; i++) {
        const Layer& l = sc.l[i];
        f << "layer " << i + 1 << " clip " << loops[l.clip].name << " opacity " << l.opacity << " blend " << l.blend
          << " pixel " << l.pixel << " chroma " << l.chroma << " mono " << l.mono << " kal " << l.kal
          << " glitch " << l.glitch << " key " << l.key << " cycle " << (int)l.cycle << " dither " << (int)l.dither
          << " invert " << (int)l.invert << " posterize " << l.posterize << " strobe " << l.strobe << "\n";
    }
    return (bool)f;
}

static bool load_scene(const std::string& path, Scene& sc, const std::vector<Loop>& loops) {
    std::ifstream f(path);
    if (!f) return false;
    auto ci = [](double v, int hi) { return std::max(0, std::min(hi, (int)v)); };
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream in(line);
        std::string tok;
        in >> tok;
        if (tok == "fb") {
            double v = 0; in >> v; sc.fb = ci(v, 3);
        } else if (tok == "layer") {
            int n = 0; in >> n;
            if (n < 1 || n > NL) continue;
            Layer& l = sc.l[n - 1];
            std::string k;
            while (in >> k) {
                if (k == "clip") {
                    std::string v; in >> v;
                    l.clip = 0;
                    for (size_t i = 0; i < loops.size(); i++) if (loops[i].name == v) l.clip = (int)i;
                    continue;
                }
                double v = 0; in >> v;
                if (k == "opacity") l.opacity = (float)std::max(0.0, std::min(1.0, v));
                else if (k == "blend") l.blend = ci(v, 1);
                else if (k == "pixel") l.pixel = ci(v, 3);
                else if (k == "chroma") l.chroma = ci(v, 3);
                else if (k == "mono") l.mono = ci(v, 4);
                else if (k == "kal") l.kal = ci(v, 3);
                else if (k == "glitch") l.glitch = ci(v, 3);
                else if (k == "key") l.key = ci(v, 3);
                else if (k == "cycle") l.cycle = v > 0.5;
                else if (k == "dither") l.dither = v > 0.5;
                else if (k == "invert") l.invert = v > 0.5;
                else if (k == "posterize") l.posterize = ci(v, 3);
                else if (k == "strobe") l.strobe = ci(v, 3);
            }
        }
    }
    sc.valid = true;
    return true;
}

// mix file lines: <scene 1-6> <hold bars> <cut|dissolve|dither|pixelwipe|flash|glitch> <transition beats>
static std::vector<MixEntry> load_mix(const std::string& path) {
    std::vector<MixEntry> m;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream in(line);
        MixEntry e;
        std::string name;
        int sc = 0;
        if (!(in >> sc >> e.bars >> name >> e.beats)) continue;
        e.scene = sc - 1;
        e.mode = 1;
        for (int i = 0; i < 6; i++) if (name == TRANS_N[i]) e.mode = i;
        if (e.scene < 0 || e.scene >= NSC) continue;
        e.bars = std::max(1, e.bars);
        e.beats = std::max(0.25, e.beats);
        m.push_back(e);
    }
    return m;
}

static void make_demo_scenes(Scene* sc, int n) {
    for (int s = 0; s < 4; s++) {
        sc[s].valid = true;
        for (int i = 0; i < NL; i++) { sc[s].l[i] = Layer(); sc[s].l[i].clip = i % n; sc[s].l[i].opacity = 0.0f; }
    }
    sc[0].l[0].opacity = 1.0f;                                                   // plasma solo
    sc[1].l[0].opacity = 1.0f; sc[1].l[0].cycle = true;                          // layers with kaleidoscope and add
    sc[1].l[1].opacity = 0.6f; sc[1].l[1].kal = 1;
    sc[1].l[2].opacity = 0.5f; sc[1].l[2].blend = 1;
    sc[2].l[0].opacity = 1.0f; sc[2].l[0].mono = 2;                              // amber base, keyed rings with feedback
    sc[2].l[3].clip = 3 % n; sc[2].l[3].opacity = 0.7f; sc[2].l[3].blend = 1; sc[2].l[3].key = 1; sc[2].l[3].chroma = 2;
    sc[2].fb = 2;
    for (int i = 0; i < NL; i++) {                                               // green dithered stack
        sc[3].l[i].opacity = i == 0 ? 1.0f : 0.5f; sc[3].l[i].blend = i >= 2 ? 1 : 0;
        sc[3].l[i].mono = 1; sc[3].l[i].dither = true;
    }
}

// ---------------------------------------------------------------- LCD user interface (CPU drawn)

static const int UW = 320, UH = 170;

// 5x7 font, ASCII 0x20..0x5A (upper case only), one byte per column, bit 0 = top row
static const uint8_t FONT5X7[59][5] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00 }, { 0x00, 0x00, 0x5F, 0x00, 0x00 }, { 0x00, 0x07, 0x00, 0x07, 0x00 }, { 0x14, 0x7F, 0x14, 0x7F, 0x14 },
    { 0x24, 0x2A, 0x7F, 0x2A, 0x12 }, { 0x23, 0x13, 0x08, 0x64, 0x62 }, { 0x36, 0x49, 0x55, 0x22, 0x50 }, { 0x00, 0x05, 0x03, 0x00, 0x00 },
    { 0x00, 0x1C, 0x22, 0x41, 0x00 }, { 0x00, 0x41, 0x22, 0x1C, 0x00 }, { 0x14, 0x08, 0x3E, 0x08, 0x14 }, { 0x08, 0x08, 0x3E, 0x08, 0x08 },
    { 0x00, 0x50, 0x30, 0x00, 0x00 }, { 0x08, 0x08, 0x08, 0x08, 0x08 }, { 0x00, 0x60, 0x60, 0x00, 0x00 }, { 0x20, 0x10, 0x08, 0x04, 0x02 },
    { 0x3E, 0x51, 0x49, 0x45, 0x3E }, { 0x00, 0x42, 0x7F, 0x40, 0x00 }, { 0x42, 0x61, 0x51, 0x49, 0x46 }, { 0x21, 0x41, 0x45, 0x4B, 0x31 },
    { 0x18, 0x14, 0x12, 0x7F, 0x10 }, { 0x27, 0x45, 0x45, 0x45, 0x39 }, { 0x3C, 0x4A, 0x49, 0x49, 0x30 }, { 0x01, 0x71, 0x09, 0x05, 0x03 },
    { 0x36, 0x49, 0x49, 0x49, 0x36 }, { 0x06, 0x49, 0x49, 0x29, 0x1E }, { 0x00, 0x36, 0x36, 0x00, 0x00 }, { 0x00, 0x56, 0x36, 0x00, 0x00 },
    { 0x08, 0x14, 0x22, 0x41, 0x00 }, { 0x14, 0x14, 0x14, 0x14, 0x14 }, { 0x00, 0x41, 0x22, 0x14, 0x08 }, { 0x02, 0x01, 0x51, 0x09, 0x06 },
    { 0x32, 0x49, 0x79, 0x41, 0x3E }, { 0x7E, 0x11, 0x11, 0x11, 0x7E }, { 0x7F, 0x49, 0x49, 0x49, 0x36 }, { 0x3E, 0x41, 0x41, 0x41, 0x22 },
    { 0x7F, 0x41, 0x41, 0x22, 0x1C }, { 0x7F, 0x49, 0x49, 0x49, 0x41 }, { 0x7F, 0x09, 0x09, 0x09, 0x01 }, { 0x3E, 0x41, 0x49, 0x49, 0x7A },
    { 0x7F, 0x08, 0x08, 0x08, 0x7F }, { 0x00, 0x41, 0x7F, 0x41, 0x00 }, { 0x20, 0x40, 0x41, 0x3F, 0x01 }, { 0x7F, 0x08, 0x14, 0x22, 0x41 },
    { 0x7F, 0x40, 0x40, 0x40, 0x40 }, { 0x7F, 0x02, 0x0C, 0x02, 0x7F }, { 0x7F, 0x04, 0x08, 0x10, 0x7F }, { 0x3E, 0x41, 0x41, 0x41, 0x3E },
    { 0x7F, 0x09, 0x09, 0x09, 0x06 }, { 0x3E, 0x41, 0x51, 0x21, 0x5E }, { 0x7F, 0x09, 0x19, 0x29, 0x46 }, { 0x46, 0x49, 0x49, 0x49, 0x31 },
    { 0x01, 0x01, 0x7F, 0x01, 0x01 }, { 0x3F, 0x40, 0x40, 0x40, 0x3F }, { 0x1F, 0x20, 0x40, 0x20, 0x1F }, { 0x3F, 0x40, 0x38, 0x40, 0x3F },
    { 0x63, 0x14, 0x08, 0x14, 0x63 }, { 0x07, 0x08, 0x70, 0x08, 0x07 }, { 0x61, 0x51, 0x49, 0x45, 0x43 },
};

static void ui_rect(uint16_t* px, int x, int y, int w, int h, uint16_t c) {
    int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(UW, x + w), y1 = std::min(UH, y + h);
    for (int yy = y0; yy < y1; yy++)
        for (int xx = x0; xx < x1; xx++) px[yy * UW + xx] = c;
}
static void ui_frame(uint16_t* px, int x, int y, int w, int h, uint16_t c) {
    ui_rect(px, x, y, w, 1, c); ui_rect(px, x, y + h - 1, w, 1, c);
    ui_rect(px, x, y, 1, h, c); ui_rect(px, x + w - 1, y, 1, h, c);
}
static int ui_text(uint16_t* px, int x, int y, const std::string& str, uint16_t c, int sc = 1) {
    for (char ch : str) {
        int u = toupper((unsigned char)ch);
        if (u < 0x20 || u > 0x5A) u = '?';
        const uint8_t* g = FONT5X7[u - 0x20];
        for (int col = 0; col < 5; col++)
            for (int row = 0; row < 7; row++)
                if ((g[col] >> row) & 1) ui_rect(px, x + col * sc, y + row * sc, sc, sc, c);
        x += 6 * sc;
    }
    return x;
}
struct UiState {
    int view = 0, sel = 0, live_scene = -1, pending = -1, trans_target = 0, trans_mode = 0, trans_mode_sel = 1;
    int mix_idx = -1, mix_bars_left = 0, fbi = 0, lcd_div = 2;
    bool dirty = false, pending_go = false, trans_active = false, mix_on = false, scan = true;
    bool hide = false, blackout = false;
    const std::vector<std::string>* guide = nullptr;
    const std::vector<std::pair<std::string, std::string>>* settings = nullptr;
    int guide_page = 0, settings_sel = 0;
    std::string toast;
    int cue_kind = 0, cue_scene = -1;   // 0 nothing staged, 1 a scene is staged, 2 a copy of the live look
    const std::vector<std::string>* clip_keys = nullptr;
    double quit_prog = 0;
    bool muted[NL] = {};
    int dim = 2, clip_bank = 0, clip_banks = 1;
    double bpm = 120, beat = 0, trans_prog = 0, trans_len_sel = 4, bright = 1.0;
};

static bool same_params(const Layer& a, const Layer& b) {
    return a.clip == b.clip && fabsf(a.opacity - b.opacity) < 1e-4f && a.blend == b.blend && a.pixel == b.pixel &&
           a.chroma == b.chroma && a.mono == b.mono && a.kal == b.kal && a.glitch == b.glitch && a.key == b.key &&
           a.cycle == b.cycle && a.dither == b.dither &&
           a.invert == b.invert && a.posterize == b.posterize && a.strobe == b.strobe;
}

// view 0: video with a status strip | view 1: layer stack | view 2: scenes and mix. pv: 320x170 video frame or null.
static void ui_draw(uint16_t* px, const uint16_t* pv, const UiState& u, const Layer* layers, const std::vector<Loop>& loops,
                    const Scene* scenes, const std::vector<MixEntry>& mix) {
    const uint16_t BG = rgb565(0, 0, 0), TXT = rgb565(90, 255, 130), DIM = rgb565(30, 120, 55), HI = rgb565(255, 176, 0),
                   RED = rgb565(255, 80, 70), STRIP = rgb565(6, 26, 12);
    if (pv && (u.view == 0 || u.hide)) {
        memcpy(px, pv, UW * UH * 2);
    } else if (pv) {   // the interface views sit on the video, dimmed
        for (int i = 0; i < UW * UH; i++) {
            uint16_t v = pv[i];
            for (int k = 0; k < u.dim; k++) v = (uint16_t)((v >> 1) & 0x7BEF);
            px[i] = v;
        }
    } else {
        std::fill(px, px + UW * UH, BG);
    }
    if (u.hide) return;
    char b[160];
    auto clipname = [&](int ci, bool brief = false) {
        std::string n = loops[ci].name;
        size_t p = n.rfind(".loop");
        if (p != std::string::npos) n.resize(p);
        if (brief) {   // drop a leading slot number such as "01-"
            size_t k = 0;
            while (k < n.size() && isdigit((unsigned char)n[k])) k++;
            if (k > 0 && k < n.size() && (n[k] == '-' || n[k] == '_' || n[k] == ' ')) n.erase(0, k + 1);
        }
        return n;
    };

    if (u.view == 1) {
        ui_text(px, 4, 4, "LAYERS", HI, 2);
        if (u.cue_kind) ui_text(px, 118, 6, "EDITING THE CUE", HI);
        snprintf(b, sizeof b, "SEL %d  BANK %d/%d  FB %g  SCAN %s  LCD 1/%d", u.sel + 1, u.clip_bank + 1, u.clip_banks, FB_V[u.fbi], u.scan ? "ON" : "OFF", u.lcd_div);
        ui_text(px, 4, 24, b, TXT);
        for (int i = 0; i < NL; i++) {
            const Layer& l = layers[i];
            int y0 = 46 + i * 28;
            uint16_t c = (l.opacity > 0.001f && !u.muted[i]) ? (i == u.sel ? HI : TXT) : DIM;
            if (i == u.sel) ui_text(px, 3, y0, ">", HI);
            snprintf(b, sizeof b, "%d", i + 1);
            ui_text(px, 12, y0, b, c);
            std::string n = clipname(l.clip);
            if (n.size() > 12) n.resize(12);
            ui_text(px, 24, y0, n, c);
            ui_frame(px, 110, y0, 52, 7, c);
            ui_rect(px, 111, y0 + 1, (int)(l.opacity * 50), 5, c);
            snprintf(b, sizeof b, "%.1f %s", l.opacity, u.muted[i] ? "MUTE" : (l.blend ? "ADD" : "ALPHA"));
            ui_text(px, 168, y0, b, c);
            std::string fx;
            auto add = [&](const char* t) { if (!fx.empty()) fx += ' '; fx += t; };
            if (l.dither) add("DITH");
            if (l.pixel) { snprintf(b, sizeof b, "PIX%g", PIXEL_V[l.pixel]); add(b); }
            if (l.chroma) { snprintf(b, sizeof b, "CHR%g", CHROMA_V[l.chroma]); add(b); }
            if (l.cycle) add("CYC");
            if (l.mono) { snprintf(b, sizeof b, "MONO-%c", MONO_N[l.mono][0]); add(b); }
            if (l.kal) { snprintf(b, sizeof b, "KAL%g", KAL_V[l.kal]); add(b); }
            if (l.glitch) { snprintf(b, sizeof b, "GLT%g", GLITCH_V[l.glitch]); add(b); }
            if (l.key) { snprintf(b, sizeof b, "KEY%g", KEYOUT_V[l.key]); add(b); }
            if (l.invert) add("INV");
            if (l.posterize) { snprintf(b, sizeof b, "POST%g", POSTERIZE_V[l.posterize]); add(b); }
            if (l.strobe) { snprintf(b, sizeof b, "STR%g", STROBE_V[l.strobe]); add(b); }
            if (fx.empty()) fx = "NO FX";
            ui_text(px, 24, y0 + 10, fx, i == u.sel ? TXT : DIM);
        }
    } else if (u.view == 5) {
        ui_text(px, 4, 4, "GALLERY", HI, 2);
        int banks = std::max(1, ((int)loops.size() + 9) / 10);
        snprintf(b, sizeof b, "BANK %d/%d   LAYER %d", u.clip_bank + 1, banks, u.sel + 1);
        ui_text(px, 4, 22, b, TXT);
        for (int slot = 0; slot < 10; slot++) {
            int idx = u.clip_bank * 10 + slot, col = slot % 5, row = slot / 5;
            int x = 4 + col * 62, y = 34 + row * 58;
            if (idx >= (int)loops.size()) { ui_frame(px, x, y, 60, 34, rgb565(15, 45, 22)); continue; }
            const Loop& L = loops[idx];
            bool cur = layers[u.sel].clip == idx;
            if (L.thumb.size() == (size_t)TW * TH) for (int yy = 0; yy < TH; yy++) memcpy(&px[(y + 1 + yy) * UW + x + 1], &L.thumb[(size_t)yy * TW], TW * 2);
            else ui_rect(px, x + 1, y + 1, TW, TH, rgb565(0, 20, 8));
            if (L.is_camera && L.thumb.empty()) ui_text(px, x + 17, y + 13, "LIVE", DIM);
            ui_frame(px, x, y, 60, 34, cur ? HI : DIM);
            for (int i = 0; i < NL; i++)
                if (layers[i].clip == idx && layers[i].opacity > 0.001f) {   // which layers use this clip
                    ui_rect(px, x + 2 + i * 10, y + 2, 9, 9, HI);
                    snprintf(b, sizeof b, "%d", i + 1);
                    ui_text(px, x + 4 + i * 10, y + 3, b, BG);
                }
            std::string key = (u.clip_keys && slot < (int)u.clip_keys->size()) ? (*u.clip_keys)[slot] : "";
            std::string nm = clipname(idx, true);
            if (nm.size() > 7) nm.resize(7);
            ui_text(px, x, y + 37, key + " " + nm, cur ? HI : TXT);
        }
    } else if (u.view == 3) {
        ui_text(px, 4, 4, "KEY GUIDE", HI, 2);
        int total = u.guide ? (int)u.guide->size() : 0, pages = std::max(1, (total + 25) / 26);
        snprintf(b, sizeof b, "PAGE %d/%d  LEFT/RIGHT ARROW", u.guide_page + 1, pages);
        ui_text(px, 4, 22, b, DIM);
        for (int i = 0; i < 26 && u.guide; i++) {
            int idx = u.guide_page * 26 + i;
            if (idx >= total) break;
            const std::string& ln = (*u.guide)[idx];
            int x = (i / 13) * 160 + 4, y = 34 + (i % 13) * 9;
            size_t tab = ln.find('\t');
            if (ln[0] == '=') { ui_text(px, x, y, ln, DIM); continue; }
            std::string label = tab == std::string::npos ? ln : ln.substr(0, tab), act = tab == std::string::npos ? "" : ln.substr(tab + 1);
            int ax = ui_text(px, x, y, label, HI) + 6;
            ui_text(px, ax, y, act, TXT);
        }
    } else if (u.view == 4) {
        int n = u.settings ? (int)u.settings->size() : 0;
        const std::string selected_name = n > 0 && u.settings_sel >= 0 && u.settings_sel < n
            ? (*u.settings)[u.settings_sel].first : "";
        const char* group = "DISPLAY";
        if (selected_name == "TEMPO" || selected_name == "TRANSITION" || selected_name == "TRANSITION LENGTH" || selected_name == "STAGED PREVIEW") group = "PLAYBACK";
        else if (selected_name == "RANDOM EFFECTS" || selected_name == "RANDOM CAMERA") group = "PERFORMANCE";
        else if (selected_name == "CAMERA ORIENTATION" || selected_name == "CAMERA MIRROR") group = "CAMERA";
        else if (selected_name.rfind("SLAVE ", 0) == 0) group = "NETWORK";
        ui_text(px, 4, 4, "SETTINGS", HI, 2);
        snprintf(b, sizeof b, "%s %d/%d", group, n ? u.settings_sel + 1 : 0, n);
        ui_text(px, 150, 7, b, HI);
        ui_text(px, 4, 22, "FN+F/X ITEM   FN+Z/C VALUE", DIM);
        const int rows = 10;
        int first = std::max(0, std::min(u.settings_sel - rows / 2, std::max(0, n - rows)));
        if (first > 0) ui_text(px, 300, 22, "^", HI);
        if (first + rows < n) ui_text(px, 300, 148, "V", HI);
        for (int i = first; i < std::min(n, first + rows); i++) {
            int y = 36 + (i - first) * 11;
            bool cur = i == u.settings_sel;
            if (cur) ui_text(px, 3, y, ">", HI);
            ui_text(px, 14, y, (*u.settings)[i].first, cur ? HI : TXT);
            ui_text(px, 170, y, (*u.settings)[i].second, cur ? HI : TXT);
        }
    } else if (u.view == 2) {
        ui_text(px, 4, 4, "SCENES", HI, 2);
        for (int sc = 0; sc < NSC; sc++) {
            int x = sc < 10 ? 4 : 160, y = 22 + (sc % 10) * 10;
            bool live = sc == u.live_scene, nxt = sc == u.pending;
            uint16_t c = !scenes[sc].valid ? DIM : (live ? HI : TXT);
            snprintf(b, sizeof b, "%c%02d", live ? '*' : (nxt ? '>' : ' '), sc + 1);
            ui_text(px, x, y, b, nxt ? RED : c);
            if (!scenes[sc].valid) { ui_text(px, x + 25, y, "EMPTY", DIM); continue; }
            std::string d;
            for (int i = 0; i < NL; i++)
                if (scenes[sc].l[i].opacity > 0.001f) { if (!d.empty()) d += '+'; d += clipname(scenes[sc].l[i].clip, true); }
            if (d.empty()) d = "BLACK";
            if (d.size() > 17) d.resize(17);
            ui_text(px, x + 25, y, d, c);
        }
        snprintf(b, sizeof b, "TRANSITION %s %g BEATS", TRANS_N[u.trans_mode_sel], u.trans_len_sel);
        ui_text(px, 4, 126, b, TXT);
        snprintf(b, sizeof b, "BRIGHTNESS %d%%  %s", (int)(u.bright * 100 + 0.5), u.blackout ? "BLACKOUT" : "");
        ui_text(px, 4, 137, b, u.blackout ? RED : DIM);
        snprintf(b, sizeof b, "MIX %s  %d/%zu", u.mix_on ? "ON" : "OFF", std::max(0, u.mix_idx) + 1, mix.size());
        ui_text(px, 164, 137, b, u.mix_on ? HI : DIM);
    }

    // footer strip on every view: tempo, bar.beat, live scene, transition or staged scene, mix, feedback, view, beat pips
    ui_rect(px, 0, 159, UW, 11, STRIP);
    ui_rect(px, 0, 159, UW, 1, DIM);
    int bar = (int)floor(u.beat / 4.0), bt = (int)floor(fmod(u.beat, 4.0));
    std::string t;
    snprintf(b, sizeof b, "%s%.1f %d.%d S%c%s", u.blackout ? "BLACK " : "", u.bpm, bar + 1, bt + 1, u.live_scene >= 0 ? 'S' : '-', u.dirty ? "*" : "");
    t = b;
    if (u.live_scene >= 0) t += std::to_string(u.live_scene + 1);
    if (u.trans_active) {
        snprintf(b, sizeof b, " >%s %s %d%%", u.trans_target >= 0 ? ("S" + std::to_string(u.trans_target + 1)).c_str() : "CUE", TRANS_N[u.trans_mode], (int)(std::min(1.0, u.trans_prog) * 100));
        t += b;
    } else if (u.cue_kind) {
        snprintf(b, sizeof b, " CUE %s%s", u.cue_scene >= 0 ? ("S" + std::to_string(u.cue_scene + 1)).c_str() : "LIVE", u.pending_go ? " ARMED" : "");
        t += b;
    }
    if (u.mix_on) { snprintf(b, sizeof b, " MIX %d/%zu", std::max(u.mix_idx, 0) + 1, mix.size()); t += b; }
    if (FB_V[u.fbi] > 0.0f) { snprintf(b, sizeof b, " FB%g", FB_V[u.fbi]); t += b; }
    if (u.bright < 0.995) { snprintf(b, sizeof b, " BR%d", (int)(u.bright * 100 + 0.5)); t += b; }
    if (t.size() > 36) t.resize(36);
    ui_text(px, 3, 161, t, u.trans_active ? HI : TXT);
    static const char* VNAMES[6] = { "", "LAYERS", "SCENES", "GUIDE", "SETTINGS", "GALLERY" };
    { std::string vn = VNAMES[u.view]; if (!vn.empty()) ui_text(px, 282 - (int)vn.size() * 6, 161, vn, DIM); }
    for (int k = 0; k < 4; k++)
        ui_rect(px, 286 + k * 8, 162, 6, 5, k == bt ? (k == 0 ? RED : TXT) : rgb565(20, 50, 28));
    if (!u.toast.empty() && u.quit_prog <= 0.0) {
        ui_rect(px, 0, 159, 282, 11, STRIP);
        ui_text(px, 3, 161, u.toast.substr(0, 45), HI);
    }
}

// ---------------------------------------------------------------- splash screen (CPU drawn, shown through the normal video path)

static void ui_splash(uint16_t* px, double t, const std::vector<std::string>& lines, double progress) {
    const uint16_t BG = rgb565(0, 5, 3), TXT = rgb565(90, 255, 130), DIM = rgb565(30, 120, 55), HI = rgb565(255, 176, 0);
    std::fill(px, px + UW * UH, BG);
    int band = (int)fmod(t * 80.0, UH + 40) - 20;                       // a slow scan band drifting down
    for (int y = std::max(0, band); y < std::min(UH, band + 18); y++) ui_rect(px, 0, y, UW, 1, rgb565(0, 14 + (y - band) / 2, 8));
    ui_frame(px, 3, 3, UW - 6, UH - 6, DIM);
    const std::string title = "VJZERO";
    int sc = 5, tw = (int)title.size() * 6 * sc - sc, tx = (UW - tw) / 2, ty = 20;
    if (fmod(t, 1.9) < 0.07) tx += (int)fmod(t * 997.0, 7.0) - 3;      // a brief jitter now and then
    ui_text(px, tx - 2, ty, title, rgb565(255, 40, 70), sc);            // red and cyan fringes under the white title
    ui_text(px, tx + 2, ty, title, rgb565(40, 220, 255), sc);
    ui_text(px, tx, ty, title, rgb565(255, 255, 255), sc);
    const std::string sub = "LIVE VISUAL MIXER FOR THE CARDPUTER ZERO";
    ui_text(px, (UW - (int)sub.size() * 6) / 2, 62, sub, HI);
    for (size_t i = 0; i < lines.size(); i++) {                          // a boot log that types itself in
        double at = 0.4 + 0.25 * (double)i;
        if (t < at) break;
        std::string l = "> " + lines[i];
        if (l.size() > 44) l.resize(44);
        int ex = ui_text(px, 22, 80 + (int)i * 10, l, TXT);
        if (t < at + 0.25 || (i + 1 == lines.size() && fmod(t, 0.6) < 0.3)) ui_rect(px, ex + 1, 80 + (int)i * 10 + 6, 5, 2, HI);   // a cursor
    }
    ui_frame(px, 22, UH - 30, UW - 44, 8, DIM);
    ui_rect(px, 24, UH - 28, (int)((UW - 48) * std::max(0.0, std::min(1.0, progress))), 4, TXT);
    if (fmod(t, 0.9) < 0.6) {
        const std::string hint = "ANY KEY TO START      FN+H FOR KEYS";
        ui_text(px, (UW - (int)hint.size() * 6) / 2, UH - 17, hint, HI);
    }
    for (int y = 1; y < UH; y += 2)                                      // scanlines
        for (int x = 0; x < UW; x++) { uint16_t v = px[y * UW + x]; px[y * UW + x] = (uint16_t)(v - ((v >> 2) & 0x39E7)); }
}

struct Stats {
    double sub = 0, gpu = 0, rd = 0, cv = 0, sw = 0, tot = 0;
    int n = 0;
    void add(double a, double g, double b, double c, double e, double f) { sub += a; gpu += g; rd += b; cv += c; sw += e; tot += f; n++; }
    void print(const char* tag, double secs) const {
        if (!n) return;
        printf("%s fps %5.1f | frame %5.1f ms | submit %4.1f | gpuwait %4.1f | read %4.1f | blit %4.1f | swap %4.1f\n",
               tag, n / secs, tot / n, sub / n, gpu / n, rd / n, cv / n, sw / n);
        fflush(stdout);
    }
};

static std::string vj_bmp(const uint16_t* rgb, int w, int h) {
    if (!rgb || w<=0 || h<=0) return {};
    const int stride=((w*3+3)/4)*4;
    std::string b(54+(size_t)stride*h,'\0');
    auto put16=[&](int o,unsigned v){b[o]=(char)v;b[o+1]=(char)(v>>8);};
    auto put32=[&](int o,unsigned v){for(int j=0;j<4;j++)b[o+j]=(char)(v>>(8*j));};
    b[0]='B';b[1]='M';put32(2,(unsigned)b.size());put32(10,54);put32(14,40);put32(18,w);put32(22,h);put16(26,1);put16(28,24);put32(34,stride*h);
    for(int y=0;y<h;y++)for(int x=0;x<w;x++){
        unsigned p=rgb[(size_t)y*w+x];size_t o=54+(size_t)(h-1-y)*stride+x*3;
        b[o]=(char)((p&31)*255/31);b[o+1]=(char)(((p>>5)&63)*255/63);b[o+2]=(char)(((p>>11)&31)*255/31);
    }
    return b;
}

int main(int argc, char** argv) {
    // Installed builds use per-user XDG directories; --dir remains a legacy override.
    const bool from_shell = getenv("GH0ST_SHELL_FD") || getenv("APPLAUNCH_LINUX_KEYBOARD_DEVICE") || getenv("APPLAUNCH_LINUX_FBDEV_DEVICE");
    {
        std::string dir_opt;
        for (int i = 1; i + 1 < argc; i++) if (std::string(argv[i]) == "--dir") dir_opt = argv[i + 1];
        const char* home = getenv("HOME");
        const char* xdg = getenv("XDG_DATA_HOME");
        const std::string data_home = xdg && *xdg ? std::string(xdg) :
            (home && *home ? std::string(home) + "/.local/share" : "");
        if (dir_opt.empty() && !data_home.empty()) {
            dir_opt = data_home + "/vjzero";
            // Only create our own directory, never rewrite or migrate user assets.
            std::string parent = data_home;
            mkdir(parent.c_str(), 0755);
            mkdir(dir_opt.c_str(), 0755);
        }
        if (dir_opt.empty() && from_shell) {
            fprintf(stderr, "vjZero: HOME/XDG_DATA_HOME unavailable; use --dir PATH\n");
            return 1;
        }
        if (!dir_opt.empty() && chdir(dir_opt.c_str()) != 0) {
            perror("vjZero data directory chdir"); return 1;
        }
    }
    const char* config_env = getenv("XDG_CONFIG_HOME");
    const char* config_home = getenv("HOME");
    const std::string config_dir = config_env && *config_env ?
        std::string(config_env) + "/vjzero" :
        (config_home && *config_home ? std::string(config_home) + "/.config/vjzero" : ".");
    if (config_dir != ".") {
        const size_t pos = config_dir.rfind('/');
        if (pos != std::string::npos) mkdir(config_dir.substr(0,pos).c_str(),0755);
        mkdir(config_dir.c_str(),0755);
    }
    const std::string config_path = config_dir + "/config.cfg";
    Config cfg;
    cfg_load(config_path, cfg);
    std::string dump_prefix;
    std::vector<long> dump_frames;
    std::string loops_dir = "loops", fb_path, dump_dir, scenes_dir = "scenes", mix_path = "mixes/default.mix", keymap_path = config_dir + "/keymap.cfg", script_path;
    int ui_dim = cfg.ui_dim >= 0 ? std::min(4, cfg.ui_dim) : 2;
    double start_bpm = cfg.bpm > 0 ? cfg.bpm : 120.0;
    bool lcd_div_set = cfg.lcd_div > 0;
    bool cam_mirror_cli = false, cam_full_cli = false;
    double splash_s = cfg.splash >= 0 ? cfg.splash : 2.5;
    bool splash_set = cfg.splash >= 0, splash_skipped = false;
    bool cam_on = true, cam_fmt_set = false;
    std::string cam_cmd = cfg.cam_cmd;
    int cam_fmt = 1;
    constexpr double ESC_SHORT_LIMIT_MS = 3000.0; // OS owns long Esc; do not quit here
    std::string kbd_path;
    bool web_enable = false, web_lan = false;
    int web_port = 8765;
    std::string web_token;
    std::string encoder_pipe;
    vjzero::Mode requested_mode=vjzero::Mode::Auto;
    bool explicit_headless=false,explicit_hdmi=false,explicit_lcd=false,explicit_camera=false,explicit_keyboard=false;
    std::string loop_set;
    std::string mix_mode = "auto";
    bool slave_snapshot = false;
    std::string slave_host = cfg.slave_host, slave_token;
    int slave_port = cfg.slave_port;
    bool slave_enabled = cfg.slave_enabled == 1;
    bool hdmi_saved = cfg.hdmi == 1;
    int hdmi_width = cfg.hdmi_width > 0 ? cfg.hdmi_width : 1280;
    int hdmi_height = cfg.hdmi_height > 0 ? cfg.hdmi_height : 720;
    int hdmi_hz = cfg.hdmi_hz > 0 ? cfg.hdmi_hz : 60;
    if (!((hdmi_width == 1280 && hdmi_height == 720) ||
          (hdmi_width == 1920 && hdmi_height == 1080)) ||
        (hdmi_hz != 30 && hdmi_hz != 60)) {
        hdmi_width = 1280; hdmi_height = 720; hdmi_hz = 60;
    }
    int card = -1, lcd_div = cfg.lcd_div > 0 ? cfg.lcd_div : 2, rot = -1, bench = 0, fps_cap = cfg.fps >= 0 ? cfg.fps : 0, lcd_view = 0;
    bool vsync = true, use_lcd = true, use_kd = false, bgr = false, scan = cfg.scan != 0, force_rgba = false, bar = true, unbind_fbcon = false, headless = false, mix_auto = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--help" || a == "-h") {
            puts("vjZero: ./spike --headless [--bench SECONDS] [--loops DIR] [--keymap FILE] [--script FILE]");
            puts("1-0 stage scenes 1-10; Shift+1-0 stage scenes 11-20; Ctrl+digits save scenes 1-10;");
            puts("Ctrl+Shift+digits save scenes 11-20. Enter takes cue on next bar; Shift+Enter immediately.");
            puts("Q-P clips, Shift+Q-P next bank, Sym+Q-P following bank. A/S/D/F select layers.");
            puts("Z-M effects; Shift+Z-M second bank; Ctrl+effects reverse; Fn arrows navigate.");
            puts("Tab cycles live views; Fn+H cycles key guide/settings; Fn+Tab belongs to gh0st OS.");
            puts("Arrow keys change settings; Gh0st handles long Esc to quit.");
            puts("--headless LCD only; without it SDL/KMSDRM drives HDMI. --card N chooses DRM device.");
            puts("--camera-cmd CMD --camera-format rgb24|yuv420 --no-camera --no-lcd");
            puts("--fps N --lcd-div N --bpm N --mix-on --no-splash --ui-dim N --view N");
            puts("--web [--web-lan --web-token SECRET] [--web-port 8765] (HTTP control)");
            puts("--set NAME (loads loops/NAME); --mix-mode manual|assisted|auto");
            puts("--mode auto|cardputer|standalone|slave; --hdmi enables SDL output");
            puts("--slave-snapshot (include versioned state envelope in web status; no network slave)");
            return 0;
        }
        else if (a == "--mode") { try { requested_mode=vjzero::parse_mode(next()); } catch(const std::invalid_argument& e){fprintf(stderr,"%s\n",e.what());return 2;} }
        else if (a == "--hdmi") explicit_hdmi=true;
        else if (a == "--encoder-pipe") encoder_pipe = next();
        else if (a == "--web") web_enable = true;
        else if (a == "--web-lan") { web_enable = true; web_lan = true; }
        else if (a == "--web-port") web_port = atoi(next());
        else if (a == "--web-token") web_token = next();
        else if (a == "--set") loop_set = next();
        else if (a == "--mix-mode") mix_mode = next();
        else if (a == "--slave-snapshot") slave_snapshot = true;
        else if (a == "--slave-host") { slave_host = next(); slave_enabled = true; }
        else if (a == "--slave-port") slave_port = atoi(next());
        else if (a == "--slave-token") slave_token = next();
        else if (a == "--loops") loops_dir = next();
        else if (a == "--scenes") scenes_dir = next();
        else if (a == "--mix") mix_path = next();
        else if (a == "--keymap") keymap_path = next();
        else if (a == "--script") script_path = next();
        else if (a == "--ui-dim") ui_dim = std::max(0, std::min(4, atoi(next())));
        else if (a == "--no-grab" || a == "--grab") fprintf(stderr, "%s ignored: keyboard belongs to Gh0st\n", a.c_str());
                else if (a == "--dir") next();
        else if (a == "--splash") { splash_s = std::max(0.0, atof(next())); splash_set = true; }
        else if (a == "--no-splash") { splash_s = 0; splash_set = true; }
        else if (a == "--no-camera") {cam_on=false;explicit_camera=true;}
        else if (a == "--camera-cmd") cam_cmd = next();
        else if (a == "--camera-format") { cam_fmt = std::string(next()) == "rgb24" ? 0 : 1; cam_fmt_set = true; }
        else if (a == "--camera-mirror") cam_mirror_cli = true;
        else if (a == "--camera-full-range") cam_full_cli = true;
        else if (a == "--kbd") {kbd_path=next();explicit_keyboard=true;}
        else if (a == "--quit-hold") { next(); fprintf(stderr, "--quit-hold ignored: Gh0st owns long Esc\n"); }
        else if (a == "--fb") {fb_path=next();explicit_lcd=true;}
        else if (a == "--dump-loops") dump_dir = next();
        else if (a == "--card") {card=atoi(next());explicit_hdmi=true;}
        else if (a == "--lcd-div") { lcd_div = std::max(1, atoi(next())); lcd_div_set = true; }
        else if (a == "--rot") rot = atoi(next());
        else if (a == "--bench") bench = atoi(next());
        else if (a == "--fps") fps_cap = atoi(next());
        else if (a == "--rgba-preview") force_rgba = true;
        else if (a == "--nobar") bar = false;
        else if (a == "--view") lcd_view = std::max(0, std::min(4, atoi(next())));
        else if (a == "--unbind-fbcon") unbind_fbcon = true;
        else if (a == "--headless") {headless=true;explicit_headless=true;}
        else if (a == "--mix-on") mix_auto = true;
        else if (a == "--ui-dump") dump_prefix = next();
        else if (a == "--dump-frames") { std::stringstream ss(next()); std::string t; while (std::getline(ss, t, ',')) dump_frames.push_back(atol(t.c_str())); }
        else if (a == "--bpm") start_bpm = atof(next());
        else if (a == "--novsync") vsync = false;
        else if (a == "--no-lcd") {use_lcd=false;explicit_lcd=true;}
        else if (a == "--no-kd") use_kd = false;
        else if (a == "--bgr") bgr = true;
        else { fprintf(stderr, "unknown option %s\n", a.c_str()); return 1; }
    }
    if (!loop_set.empty()) {
        if (loop_set.size() > 64 || loop_set.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos) {
            fprintf(stderr, "invalid loop set name (letters, numbers, underscore, hyphen only)\n"); return 1;
        }
        loops_dir += "/" + loop_set;
    }
    if (mix_mode != "manual" && mix_mode != "assisted" && mix_mode != "auto") {
        fprintf(stderr, "--mix-mode must be manual, assisted or auto\n"); return 1;
    }
    const auto runtime=vjzero::detect(requested_mode);
    if(runtime.mode==vjzero::Mode::Cardputer){
        if(!explicit_headless&&!explicit_hdmi)headless=!hdmi_saved;
        if(!explicit_lcd)use_lcd=runtime.lcd;
        if(kbd_path.empty()&&runtime.keyboard)kbd_path=runtime.input_device;
        if(fb_path.empty()&&runtime.lcd)fb_path=runtime.framebuffer;
    }else{
        if(!explicit_lcd)use_lcd=false;
        if(!explicit_camera)cam_on=false;
        if(runtime.mode==vjzero::Mode::Slave)web_enable=true;
    }
    // The saved HDMI preference must select the same DRM card as --card 0.
    // Without this SDL/KMSDRM may initialise the Cardputer LCD DRM card.
    if (runtime.mode == vjzero::Mode::Cardputer && !headless && card < 0) {
        card = 0;
        printf("HDMI preference: selecting DRM card 0 (HDMI-A-1)\n");
    }
    printf("runtime: %s LCD=%d camera=%d HDMI=%d DRM_CARD=%d\n",
           vjzero::name(runtime.mode),(int)use_lcd,(int)cam_on,(int)!headless,card);
    if (headless && !lcd_div_set) lcd_div = 1;    // the LCD is the only output, so refresh it every frame (about 3ms of CPU per frame)
    if (fb_path.empty())
        for (const char* var : { "APPLAUNCH_LINUX_FBDEV_DEVICE", "LV_LINUX_FBDEV_DEVICE" })
            if (const char* v = getenv(var)) if (*v && fb_path.empty()) fb_path = v;
    if (bench > 0 && !splash_set) splash_s = 0;   // benchmarks measure the steady state
    if (runtime.mode == vjzero::Mode::Cardputer) {
        if (from_shell) printf("started by Gh0st shell (shared keyboard and LCD)\n");
        else printf("Cardputer standalone launch: keyboard may be shared; prefer Gh0st home screen\n");
    }
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    if (!dump_dir.empty()) {
        mkdir(dump_dir.c_str(), 0755);
        for (int k = 0; k < 4; k++) {
            Loop L;
            make_synth(k, L);
            char p[512];
            snprintf(p, sizeof p, "%s/%02d-%s.loop", dump_dir.c_str(), k + 1, L.name.c_str());
            printf("%s %s\n", write_loop(p, L) ? "wrote" : "FAILED", p);
        }
        return 0;
    }

    // ---- load loops
    std::vector<Loop> loops;
    {
        std::vector<std::string> files;
        if (DIR* d = opendir(loops_dir.c_str())) {
            while (dirent* e = readdir(d)) {
                std::string n = e->d_name;
                if (n.size() > 5 && n.substr(n.size() - 5) == ".loop") files.push_back(n);
            }
            closedir(d);
        }
        std::sort(files.begin(), files.end());
        for (auto& n : files) {
            if (loops.size() >= 64) break;
            Loop L;
            if (load_loop(loops_dir + "/" + n, L)) { L.name = n; make_thumb(L); loops.push_back(std::move(L)); }
        }
        if (loops.empty()) {
            if (!loop_set.empty()) { fprintf(stderr, "loop set %s has no supported .loop files\n", loop_set.c_str()); return 1; }
            printf("no loops in %s, using 4 built-in synthetic loops\n", loops_dir.c_str());
            for (int k = 0; k < 4; k++) { Loop L; make_synth(k, L); make_thumb(L); loops.push_back(std::move(L)); }
        } else {
            printf("loaded %zu loops from %s\n", loops.size(), loops_dir.c_str());
        }
    }

    // ---- camera: appears as one more clip, called CAMERA, and only runs while a layer shows it
    const int real_loops = (int)loops.size();
    const bool cam_custom = !cam_cmd.empty();
    Camera cam;
    int cam_idx = -1;
    if (cam_on) {
        if (cam_cmd.empty()) cam_cmd = default_camera_cmd();
        if (!cam_cmd.empty()) {
            cam.cmd = cam_cmd;
            cam.fmt = cam_fmt_set ? cam_fmt : (cam_cmd.find("yuv420") != std::string::npos ? 1 : 0);
            cam.mirror = cam_mirror_cli || cfg.cam_mirror == 1;
            cam.orientation = cfg.cam_orientation >= 0 ? std::max(0, std::min(3, cfg.cam_orientation)) : 2;
            cam.full_range = cam_full_cli || cfg.cam_full == 1;
            Loop L;
            L.name = "CAMERA";
            L.is_camera = true;
            L.nframes = 1;
            L.beats = 0;
            cam_idx = (int)loops.size();
            loops.push_back(std::move(L));
            printf("camera: %s (starts when a layer shows the CAMERA clip, Fn+V)\n", cam_cmd.substr(0, cam_cmd.find(' ')).c_str());
        } else {
            printf("camera: no rpicam-vid or libcamera-vid found, camera clip disabled\n");
        }
    }

    // ---- SDL + GLES2
    SDL_Window* win = nullptr;
    SDL_GLContext ctx = nullptr;
    int dw = W, dh = H, scale = 1;
    EGLDisplay egl_dpy = EGL_NO_DISPLAY;
    EGLContext egl_ctx = EGL_NO_CONTEXT;
    if (!headless) {
        if (card >= 0) SDL_SetHint("SDL_KMSDRM_DEVICE_INDEX", std::to_string(card).c_str());
        if (SDL_Init(SDL_INIT_VIDEO) != 0) {
            const std::string error = SDL_GetError();
            fprintf(stderr, "SDL_Init HDMI failed: %s\n", error.c_str());
            // VJZERO_HDMI_FALLBACK_V1: retry in known-good offscreen mode.
            // A new process avoids using an incompletely initialized SDL/EGL state.
            if (runtime.mode == vjzero::Mode::Cardputer && !headless) {
                fprintf(stderr, "HDMI unavailable: restarting vjZero LCD-only; saved HDMI setting unchanged\n");
                SDL_Quit();
                std::vector<std::string> args;
                for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
                args.emplace_back("--headless");
                std::vector<char*> av;
                for (auto& arg : args) av.push_back(&arg[0]);
                av.push_back(nullptr);
                execv("/proc/self/exe", av.data());
                perror("execv LCD fallback");
            }
            return 1;
        }
        printf("SDL video driver: %s\n", SDL_GetCurrentVideoDriver());
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        // KMSDRM can expose only its current mode through SDL even when DRM
        // advertises 720p. Do not treat SDL_GetClosestDisplayMode as proof
        // that the connector cannot support the requested resolution.
        SDL_DisplayMode wanted{};
        wanted.w = hdmi_width; wanted.h = hdmi_height; wanted.refresh_rate = hdmi_hz;
        SDL_DisplayMode chosen{};
        bool exact = false;
        const int displays = SDL_GetNumVideoDisplays();
        if (displays > 0) {
            int count = SDL_GetNumDisplayModes(0);
            for (int i = 0; i < count; ++i) {
                SDL_DisplayMode candidate{};
                if (SDL_GetDisplayMode(0, i, &candidate) == 0 &&
                    candidate.w == wanted.w && candidate.h == wanted.h &&
                    abs(candidate.refresh_rate - wanted.refresh_rate) <= 1) {
                    chosen = candidate; exact = true; break;
                }
            }
        }
        if (exact) {
            win = SDL_CreateWindow("vj", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED,
                                   chosen.w, chosen.h, SDL_WINDOW_OPENGL);
            if (win && SDL_SetWindowDisplayMode(win, &chosen) == 0 &&
                SDL_SetWindowFullscreen(win, SDL_WINDOW_FULLSCREEN) == 0) {
                printf("HDMI requested exclusive mode %dx%d@%d\n", chosen.w, chosen.h, chosen.refresh_rate);
            } else {
                fprintf(stderr, "HDMI exclusive mode setup failed: %s; trying current display mode\n", SDL_GetError());
                if (win) SDL_DestroyWindow(win);
                win = nullptr;
            }
        } else {
            fprintf(stderr, "HDMI: SDL/KMSDRM does not enumerate %dx%d@%d; using current display mode\n",
                    wanted.w, wanted.h, wanted.refresh_rate);
        }
        if (!win) {
            // Preserve the last verified working presentation path. This does
            // not force a new scanout mode; the current DRM mode is used.
            win = SDL_CreateWindow("vj", 0, 0, 0, 0,
                                   SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP);
        }
        if (!win) { fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()); return 1; }
        SDL_DisplayMode actual{};
        if (SDL_GetWindowDisplayMode(win, &actual) == 0)
            printf("HDMI SDL window mode %dx%d@%d\n", actual.w, actual.h, actual.refresh_rate);
        ctx = SDL_GL_CreateContext(win);
        if (!ctx) { fprintf(stderr, "SDL_GL_CreateContext: %s\n", SDL_GetError()); return 1; }
        SDL_GL_SetSwapInterval(vsync ? 1 : 0);
        SDL_ShowCursor(SDL_DISABLE);
        SDL_GL_GetDrawableSize(win, &dw, &dh);
        scale = std::max(1, std::min(dw / W, dh / H));
        printf("GL renderer: %s | %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
        printf("HDMI drawable %dx%d, integer scale %dx\n", dw, dh, scale);
    } else {
        // LCD only: a surfaceless EGL context on the GPU render node, everything renders into framebuffer objects
        auto get_plat = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
        if (get_plat) egl_dpy = get_plat(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
        if (egl_dpy == EGL_NO_DISPLAY) egl_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLint emaj = 0, emin = 0;
        if (egl_dpy == EGL_NO_DISPLAY || !eglInitialize(egl_dpy, &emaj, &emin)) { fprintf(stderr, "EGL init failed (0x%x)\n", eglGetError()); return 1; }
        eglBindAPI(EGL_OPENGL_ES_API);
        // a surfaceless display has no window configs, so ask for pbuffer-capable ones and fall back to no surface type
        const EGLint cfg_attr_pb[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
        const EGLint cfg_attr_none[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
        EGLConfig cfg;
        EGLint ncfg = 0;
        if (!eglChooseConfig(egl_dpy, cfg_attr_pb, &cfg, 1, &ncfg) || ncfg < 1)
            if (!eglChooseConfig(egl_dpy, cfg_attr_none, &cfg, 1, &ncfg) || ncfg < 1) {
                fprintf(stderr, "no usable EGL config (0x%x)\n", eglGetError());
                return 1;
            }
        const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
        egl_ctx = eglCreateContext(egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
        if (egl_ctx == EGL_NO_CONTEXT || !eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, egl_ctx)) {
            fprintf(stderr, "EGL context failed (0x%x); headless mode needs surfaceless context support\n", eglGetError());
            return 1;
        }
        printf("headless EGL %d.%d (%s), no HDMI output\n", emaj, emin, eglQueryString(egl_dpy, EGL_VENDOR));
        printf("GL renderer: %s | %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    }

    GLuint vs = compile(GL_VERTEX_SHADER, VS);
    GLuint pLayer = link_prog(vs, compile(GL_FRAGMENT_SHADER, FS_LAYER));
    GLuint pScreen = link_prog(vs, compile(GL_FRAGMENT_SHADER, FS_SCREEN));
    GLuint pFb = link_prog(vs, compile(GL_FRAGMENT_SHADER, FS_FB));
    GLuint pTrans = link_prog(vs, compile(GL_FRAGMENT_SHADER, FS_TRANS));
    GLint tFlip = glGetUniformLocation(pTrans, "u_flip"), tA = glGetUniformLocation(pTrans, "u_a"),
          tB = glGetUniformLocation(pTrans, "u_b"), tP = glGetUniformLocation(pTrans, "u_p"),
          tMode = glGetUniformLocation(pTrans, "u_mode");
    auto LU = [&](const char* n) { return glGetUniformLocation(pLayer, n); };
    GLint lFlip = LU("u_flip"), lIdx = LU("u_idx"), lPal = LU("u_pal"), lOp = LU("u_opacity"), lDith = LU("u_dither"),
          lTime = LU("u_time"), lPixel = LU("u_pixel"), lChroma = LU("u_chroma"), lCycle = LU("u_cycle"),
          lNcol = LU("u_ncol"), lMono = LU("u_mono"), lTint = LU("u_tint"), lKal = LU("u_kal"),
          lGlitch = LU("u_glitch"), lKey = LU("u_key"), lRgb = LU("u_rgb"),
          lInvert = LU("u_invert"), lPosterize = LU("u_posterize"), lStrobe = LU("u_strobe");
    GLint fFlip = glGetUniformLocation(pFb, "u_flip"), fCur = glGetUniformLocation(pFb, "u_cur"),
          fPrev = glGetUniformLocation(pFb, "u_prev"), fAmt = glGetUniformLocation(pFb, "u_amt"),
          fZoom = glGetUniformLocation(pFb, "u_zoom");
    GLint sFlip = glGetUniformLocation(pScreen, "u_flip"), sTex = glGetUniformLocation(pScreen, "u_tex"),
          sScan = glGetUniformLocation(pScreen, "u_scan"), sH = glGetUniformLocation(pScreen, "u_srcH"),
          sBright = glGetUniformLocation(pScreen, "u_bright");

    static const float quad[8] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    GLuint vbo;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    GLuint camTex = make_tex(W, H, GL_RGB, nullptr);
    GLuint spTex;
    glGenTextures(1, &spTex);
    glBindTexture(GL_TEXTURE_2D, spTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, UW, UH, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, nullptr);
    std::vector<uint16_t> splash_px((size_t)UW * UH);
    std::vector<std::string> splash_lines;
    std::vector<uint8_t> cam_buf((size_t)W * H * 3, 0);
    double cam_last_used = 0;
    bool cam_fail_reported = false;
    GLuint fboTex = make_tex(W, H, GL_RGBA, nullptr), fbo;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fboTex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { fprintf(stderr, "FBO incomplete\n"); return 1; }
    GLuint fbTex[2], fbFbo[2];
    for (int i = 0; i < 2; i++) {
        fbTex[i] = make_tex(W, H, GL_RGBA, nullptr);
        glGenFramebuffers(1, &fbFbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, fbFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbTex[i], 0);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    GLuint rtTex[2], rtFbo[2];   // [0] incoming scene, [1] transition result
    for (int i = 0; i < 2; i++) {
        rtTex[i] = make_tex(W, H, GL_RGBA, nullptr);
        glGenFramebuffers(1, &rtFbo[i]);
        glBindFramebuffer(GL_FRAMEBUFFER, rtFbo[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rtTex[i], 0);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);

    Layer layers[NL];
    for (int i = 0; i < NL; i++) {
        layers[i].clip = i % real_loops;
        layers[i].opacity = i == 0 ? 1.0f : 0.5f;
        layers[i].blend = i >= 2 ? 1 : 0;
        layers[i].idx = make_tex(W, H, GL_LUMINANCE, nullptr);
        layers[i].pal = make_tex(256, 1, GL_RGBA, nullptr);
    }
    Layer next[NL];   // layer slots for the incoming scene during a transition
    for (int i = 0; i < NL; i++) {
        next[i].idx = make_tex(W, H, GL_LUMINANCE, nullptr);
        next[i].pal = make_tex(256, 1, GL_RGBA, nullptr);
    }

    // ---- LCD
    LCD lcd;
    lcd.bgr = bgr;
    if (use_lcd) {
        if (fb_path.empty()) fb_path = "/dev/fb_lcd";
        lcd_open(lcd, fb_path.c_str(), rot);
        if (lcd.ok && use_kd && !from_shell) tty_graphics(true);
        if (lcd.ok && unbind_fbcon && !from_shell) fbcon_unbind(true);
    }
    std::vector<uint8_t> rb((size_t)W * H * 4);
    std::vector<uint16_t> rb16(320 * 170);
    GLuint pvFbo = 0, pvRb = 0;
    bool pv565 = false;
    if ((lcd.ok || !dump_prefix.empty()) && !force_rgba) {
        glGenRenderbuffers(1, &pvRb);
        glBindRenderbuffer(GL_RENDERBUFFER, pvRb);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGB565, 320, 170);
        glGenFramebuffers(1, &pvFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, pvFbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, pvRb);
        GLint rf = 0, rt = 0;
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_FORMAT, &rf);
        glGetIntegerv(GL_IMPLEMENTATION_COLOR_READ_TYPE, &rt);
        pv565 = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE && rf == GL_RGB && rt == GL_UNSIGNED_SHORT_5_6_5;
        printf("LCD preview path: %s (read format 0x%x type 0x%x)\n", pv565 ? "RGB565 direct" : "RGBA fallback", rf, rt);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    float master_bright = cfg.bright >= 0 ? (float)std::min(1.0, cfg.bright) : 1.0f;
    bool blackout = false;
    auto draw_screen = [&](GLuint tex, float scanflag) {
        glUseProgram(pScreen);
        glUniform1f(sFlip, 0.0f);
        glUniform1i(sTex, 0);
        glUniform1f(sScan, scanflag);
        glUniform1f(sH, (float)H);
        glUniform1f(sBright, blackout ? 0.0f : master_bright);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    };

    // ---- state
    int sel = 0, fbi = 0, fbcur = 0;
    bool fb_clear = false;
    Scene scenes[NSC];
    for (int i = 0; i < NSC; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%02d.scene", scenes_dir.c_str(), i + 1);
        if (load_scene(p, scenes[i], loops)) printf("loaded %s\n", p);
    }
    if (!scenes[0].valid && !scenes[1].valid && !scenes[2].valid && !scenes[3].valid) {
        make_demo_scenes(scenes, real_loops);
        printf("no scene files in %s, using 4 demo scenes (Ctrl+5..0 saves the live state into a slot)\n", scenes_dir.c_str());
    }
    std::vector<MixEntry> mix = load_mix(mix_path);
    if (mix.empty()) {
        mix = { { 0, 4, 1, 2 }, { 1, 4, 2, 2 }, { 2, 4, 4, 1 }, { 3, 4, 3, 4 } };
        printf("no mix file at %s, using a demo mix (M starts it)\n", mix_path.c_str());
    } else {
        printf("loaded mix %s (%zu entries)\n", mix_path.c_str(), mix.size());
    }
    static const double LEN_V[5] = { 1, 2, 4, 8, 16 };
    int cfg_len_idx = 2;
    for (int i = 0; i < 5; i++) if (cfg.trans_len == LEN_V[i]) cfg_len_idx = i;
    const bool mix_start = mix_auto;
    int pending = -1, trans_target = -1, trans_mode_sel = cfg.trans >= 0 ? std::min(5, cfg.trans) : 1, trans_len_i = cfg_len_idx, trans_mode = 0, mix_idx = -1, mix_bars_left = 0, last_bar = 0;
    bool pending_go = false, trans_active = false, mix_on = false;
    bool mix_assisted = mix_mode == "assisted";
    double trans_start = 0, trans_len = 4;
    int live_scene = -1;
    // the cue: a staged look that the LCD previews and the edit keys change until it is taken live
    Layer cue[NL];
    for (int i = 0; i < NL; i++) { cue[i].idx = make_tex(W, H, GL_LUMINANCE, nullptr); cue[i].pal = make_tex(256, 1, GL_RGBA, nullptr); }
    bool cue_custom = false;
    int cue_fb = 0;
    int preview_mode = cfg.preview >= 0 ? std::min(3, cfg.preview) : 0;   // 0 auto, 1 picture in picture, 2 full screen, 3 off
    Scene trans_snap;
    int trans_live_idx = -1;
    GLuint cueTex = make_tex(W, H, GL_RGBA, nullptr), cueFbo;
    glGenFramebuffers(1, &cueFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, cueFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, cueTex, 0);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    struct Setting { std::string name; std::function<std::string()> get; std::function<void(int)> change; };
    std::vector<Setting> settings;
    int settings_sel = 0, guide_page = 0;
    bool slave_text_edit = false, slave_edit_token = false;
    std::string slave_edit_buffer;
    std::vector<GuideEntry> guide_entries;
    std::vector<std::string> guide_lines;
    std::vector<std::string> clip_keys;
    bool esc_down = false, paused = false;
    double esc_t0 = 0;
    std::string action_toast;
    double action_toast_until = 0;
    auto toast = [&](const std::string& text) { action_toast = upper_str(text); action_toast_until = now_ms() + 1800; };
    int shell_fd = -1;
    int clip_bank = 0;
    bool layer_muted[NL] = { false, false, false, false };
    bool solo_active = false;
    bool solo_saved_muted[NL] = { false, false, false, false };
    if (mix_start && mix_mode == "auto") { mix_on = true; mix_idx = -1; mix_bars_left = 1; printf("mix starts on the first bar\n"); }
    std::vector<uint16_t> pv_top(320 * 170), ui_buf(320 * 170);
    double bpm = start_bpm, beat = 0.0;
    // Test7: local renderer-beat scheduled take, not network clock synchronisation.
    int sync_scene = -1;
    uint64_t sync_sequence = 0;
    double sync_target_beat = -1.0;
    std::vector<double> taps;
    Stats win_st, all_st;
    double t0 = now_ms(), last = t0, win_start = t0, prev_tot = 16.7;
    long frame = 0;
    const char* blend_names[] = { "alpha", "add" };
    auto status = [&]() {
        Layer& l = layers[sel];
        printf("layer %d | clip %d (%s) | op %.1f %s | fx dith %d pix %g chr %g cyc %d mono %s kal %g glt %g key %g | feedback %g | scan %d | bpm %.1f | %s\n",
               sel + 1, l.clip, loops[l.clip].name.c_str(), l.opacity, blend_names[l.blend], (int)l.dither, PIXEL_V[l.pixel],
               CHROMA_V[l.chroma], (int)l.cycle, MONO_N[l.mono], KAL_V[l.kal], GLITCH_V[l.glitch], KEYOUT_V[l.key], FB_V[fbi],
               (int)scan, bpm, lcd.ok ? (std::string("lcd 1/") + std::to_string(lcd_div)).c_str() : "no LCD");
    };
    status();

    auto apply_scene = [&](const Scene& sc) {
        for (int i = 0; i < NL; i++) copy_params(layers[i], sc.l[i]);
        if (fbi != sc.fb) { fbi = sc.fb; fb_clear = true; }
    };
    auto begin_transition = [&](const Scene& snap, int live_idx, int mode, double beats_len) {
        const std::string what = live_idx >= 0 ? "scene " + std::to_string(live_idx + 1) : std::string("the staged look");
        if (mode == 0) { apply_scene(snap); live_scene = live_idx; printf("cut to %s\n", what.c_str()); return; }
        for (int i = 0; i < NL; i++) { copy_params(next[i], snap.l[i]); next[i].last_clip = -1; next[i].last_frame = -1; }
        trans_snap = snap; trans_live_idx = live_idx; trans_target = live_idx;
        trans_active = true; trans_mode = mode; trans_start = beat; trans_len = beats_len;
        printf("transition to %s: %s over %g beats\n", what.c_str(), TRANS_N[mode], beats_len);
    };
    auto start_transition = [&](int target, int mode, double beats_len) {
        if (target < 0 || target >= NSC || !scenes[target].valid) { printf("scene %d is empty\n", target + 1); return; }
        begin_transition(scenes[target], target, mode, beats_len);
    };
    auto render_layers = [&](Layer* ls, GLuint target, double fs_t) {
        glBindFramebuffer(GL_FRAMEBUFFER, target);
        glViewport(0, 0, W, H);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(pLayer);
        glUniform1f(lFlip, 1.0f);
        glUniform1i(lIdx, 0);
        glUniform1i(lPal, 1);
        glUniform1f(lTime, (float)fmod((fs_t - t0) / 1000.0, 1000.0));
        glEnable(GL_BLEND);
        for (int i = 0; i < NL; i++) {
            Layer& l = ls[i];
            if (l.opacity <= 0.001f || (ls == layers && layer_muted[i])) continue;
            const Loop& L = loops[l.clip];
            if (L.is_camera) {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, camTex);
                glUniform1f(lRgb, 1.0f);
            } else {
                glUniform1f(lRgb, 0.0f);
                double pos = L.beats > 0 ? fmod(beat, (double)L.beats) / L.beats
                                         : fmod((fs_t - t0) / 1000.0 * L.fps / L.nframes, 1.0);
                if (L.pingpong) { pos *= 2.0; if (pos > 1.0) pos = 2.0 - pos; }
                int fr = std::min(L.nframes - 1, (int)(pos * L.nframes));
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, l.pal);
                if (l.clip != l.last_clip) {
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, L.pal);
                    l.last_frame = -1;
                    l.last_clip = l.clip;
                }
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, l.idx);
                if (fr != l.last_frame) {
                    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_LUMINANCE, GL_UNSIGNED_BYTE, &L.data[(size_t)fr * W * H]);
                    l.last_frame = fr;
                }
            }
            glUniform1f(lOp, l.opacity);
            glUniform1f(lDith, l.dither ? 1.0f : 0.0f);
            glUniform1f(lPixel, PIXEL_V[l.pixel]);
            glUniform1f(lChroma, CHROMA_V[l.chroma]);
            glUniform1f(lNcol, (float)L.ncol);
            glUniform1f(lCycle, l.cycle ? (float)fmod(beat * L.ncol / 8.0, (double)L.ncol) : 0.0f);   // one rotation per 8 beats
            glUniform1f(lMono, l.mono ? 1.0f : 0.0f);
            glUniform3fv(lTint, 1, TINT_V[l.mono]);
            glUniform1f(lKal, KAL_V[l.kal]);
            glUniform1f(lGlitch, GLITCH_V[l.glitch]);
            glUniform1f(lKey, KEYOUT_V[l.key]);
            glUniform1f(lInvert, l.invert ? 1.0f : 0.0f);
            glUniform1f(lPosterize, POSTERIZE_V[l.posterize]);
            glUniform1f(lStrobe, STROBE_V[l.strobe]);
            glBlendFunc(GL_SRC_ALPHA, l.blend ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        glDisable(GL_BLEND);
    };

    // Background-only slave network I/O; local rendering never waits for HTTP.
    vjzero::SlaveForwarder slave_forward;
    int slave_octet = 0;
    auto slave_ip_parts = [&]() {
        std::array<int,4> p{{192,168,1,60}};
        unsigned a,b,c,d;
        if (sscanf(slave_host.c_str(), "%u.%u.%u.%u", &a,&b,&c,&d)==4 &&
            a<=255 && b<=255 && c<=255 && d<=255) p={{(int)a,(int)b,(int)c,(int)d}};
        return p;
    };
    // The token lives in a separate private file, never in config.cfg.
    if (slave_token.empty()) {
        std::ifstream secret(config_dir + "/slave.token");
        if (secret) std::getline(secret, slave_token);
        slave_token = trim_str(slave_token);
    }
    if (runtime.mode == vjzero::Mode::Cardputer && slave_enabled && !slave_host.empty()) {
        if (!slave_forward.start(slave_host, slave_port, slave_token))
            fprintf(stderr, "slave forwarding disabled: invalid configuration\n");
        else printf("native slave forwarding enabled\n");
    }
    // ---- key map and actions
    std::vector<std::string> km_warn;
    {
        std::ifstream test(keymap_path);
        if (!test) {
            std::ofstream out(keymap_path);
            if (out) { out << DEFAULT_KEYMAP; printf("wrote the default key map to %s\n", keymap_path.c_str()); }
        }
    }
    auto load_keymap_file = [&]() {
        std::ifstream f(keymap_path);
        std::stringstream ss;
        if (f) ss << f.rdbuf(); else ss << DEFAULT_KEYMAP;
        km_warn.clear();
        guide_entries.clear();
        KeyMap m = parse_keymap(ss.str(), km_warn, &guide_entries);
        guide_lines = build_guide(guide_entries);
        guide_page = 0;
        clip_keys.assign(10, "");
        for (auto& kv : m)
            if (kv.second.act == A_CLIP && kv.first.second == 0 && kv.second.arg >= 1 && kv.second.arg <= 10)
                clip_keys[(int)kv.second.arg - 1] = upper_str(key_name(kv.first.first));
        if (f && ss.str().find("keymap version 11") == std::string::npos)
            printf("note: %s is from an older version (newer bindings such as the staged preview are missing); delete it to regenerate the defaults\n", keymap_path.c_str());
        for (auto& w : km_warn) fprintf(stderr, "%s: %s\n", keymap_path.c_str(), w.c_str());
        printf("key map: %zu bindings from %s\n", m.size(), f ? keymap_path.c_str() : "built-in defaults");
        return m;
    };
    KeyMap keymap = load_keymap_file();

    Evdev kbd;
    if(runtime.mode==vjzero::Mode::Cardputer||explicit_keyboard)evdev_open(kbd,kbd_path,false);
    if (kbd.fds.empty() && (runtime.mode==vjzero::Mode::Cardputer||explicit_keyboard)) fprintf(stderr, "no keyboard found under /dev/input (permission? start it from the home screen, or run as root); only --script input will work\n");

    bool ui_hide = false;

    auto link_send = [&](const std::string& msg) { if (shell_fd >= 0) send(shell_fd, msg.data(), msg.size(), MSG_NOSIGNAL | MSG_DONTWAIT); };
    std::mt19937 rng((unsigned)time(nullptr) ^ (unsigned)now_ms());
    int rand_fx = cfg.rand_fx >= 0 ? std::min(2, cfg.rand_fx) : 1;   // how many effects a random combo switches on: 0 few, 1 some, 2 many
    bool rand_cam = cfg.rand_cam == 1;                               // whether the camera can turn up in a random combo
    auto save_config = [&]() {
        std::ofstream o(config_path);
        if (!o) return;
        o << "# saved by the settings view; delete this file for defaults\n";
        o << "lcd_div = " << lcd_div << "\nfps = " << fps_cap << "\nui_dim = " << ui_dim << "\nbrightness = " << master_bright
          << "\nscanlines = " << (scan ? 1 : 0) << "\nbpm = " << bpm << "\ntransition = " << trans_mode_sel
          << "\ntransition_beats = " << LEN_V[trans_len_i] << "\nsplash = " << splash_s << "\nrandom_effects = " << rand_fx << "\nrandom_camera = " << (rand_cam ? 1 : 0) << "\npreview = " << preview_mode << "\n";
        if (cam_idx >= 0) o << "camera_orientation = " << cam.orientation << "\n";
        if (cam_idx >= 0) o << "camera_mirror = " << (cam.mirror ? 1 : 0) << "\ncamera_full_range = " << (cam.full_range ? 1 : 0) << "\n";
        if (cam_custom) o << "camera_cmd = " << cam_cmd << "\n";
        o << "slave_enabled = " << (slave_enabled ? 1 : 0) << "\n"
          << "slave_host = " << slave_host << "\n"
          << "slave_port = " << slave_port << "\n";
        o << "hdmi = " << (hdmi_saved ? 1 : 0) << "\n"
          << "hdmi_width = " << hdmi_width << "\n"
          << "hdmi_height = " << hdmi_height << "\n"
          << "hdmi_hz = " << hdmi_hz << "\n";
    };
    auto save_slave_token = [&]() -> bool {
        const std::string path = config_dir + "/slave.token";
        const std::string temp = path + ".tmp";
        int fd = open(temp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        fchmod(fd, 0600);
        const std::string data = slave_token + "\n";
        bool ok = write(fd, data.data(), data.size()) == (ssize_t)data.size();
        if (ok) ok = fsync(fd) == 0;
        if (close(fd) != 0) ok = false;
        if (ok) ok = rename(temp.c_str(), path.c_str()) == 0;
        if (!ok) unlink(temp.c_str());
        return ok;
    };
    auto finish_transition_now = [&]() {
        if (trans_active) { apply_scene(trans_snap); live_scene = trans_live_idx; trans_active = false; }
    };
    auto take_cue = [&]() {   // the staged look becomes the next live look, through the chosen transition
        Scene snap;
        snap.valid = true;
        for (int i = 0; i < NL; i++) copy_params(snap.l[i], cue[i]);
        snap.fb = cue_fb;
        int idx = pending;
        pending = -1; pending_go = false; cue_custom = false;
        begin_transition(snap, idx, trans_mode_sel, LEN_V[trans_len_i]);
    };
    // Snapshot reconciliation using the existing absolute-value API.
    // Full-state replay is serialized through the background queue. This is
    // not an atomic transaction and is intentionally rate-limited.
    double last_snapshot_ms = -1e9;
    bool snapshot_pending = true;
    auto queue_live_snapshot = [&]() {
        if (!slave_enabled || slave_host.empty() ||
            pending >= 0 || cue_custom || trans_active ||
            now_ms() - last_snapshot_ms < 3000.0) return false;
        const char* keys[11] = {"dither","pixel","chroma","cycle",
                                "mono","kal","glitch","key","invert","posterize","strobe"};
        auto value = [](const Layer& x,int k)->int {
            switch(k) {case 0:return x.dither;case 1:return x.pixel;
              case 2:return x.chroma;case 3:return x.cycle;
              case 4:return x.mono;case 5:return x.kal;
              case 6:return x.glitch;case 7:return x.key;
                      case 8:return x.invert;case 9:return x.posterize;default:return x.strobe;}
        };
        for(int i=0;i<NL;i++) {
            const Layer& l=layers[i];
            auto emit=[&](const std::string& key,int v) {
                return slave_forward.enqueue(("live_"+key).c_str(),i*1000+v);
            };
            if(l.clip>=0 && l.clip<real_loops && !emit("clip",l.clip)) return false;
            if(!emit("opacity",std::max(0,std::min(100,(int)lroundf(l.opacity*100.f)))))return false;
            if(!emit("blend",l.blend))return false;
            for(int k=0;k<11;k++)if(!emit(keys[k],value(l,k)))return false;
            if(!slave_forward.enqueue("state_mute",i*1000+(layer_muted[i]?1:0)))return false;
        }
        last_snapshot_ms=now_ms();
        printf("slave snapshot queued: four live layers\n");
        return true;
    };
    bool action_from_web = false;
    auto do_action = [&](const Binding& bd) {
        const bool forward_local = !action_from_web;
        const int pending_before = pending;
        const bool go_before = pending_go;
        const bool cue_before = cue_custom;
        const int edit_layer_before = sel;
        const bool editing_cue_before = pending >= 0 || cue_custom;
        Layer before_layers[NL];
        for (int i=0;i<NL;i++) copy_params(before_layers[i], (editing_cue_before ? cue : layers)[i]);
        bool before_muted[NL];
        for (int i=0;i<NL;i++) before_muted[i]=layer_muted[i];
        Layer* tgt = (pending >= 0 || cue_custom) ? cue : layers;   // edits go to the staged look while there is one
        Layer& l = tgt[sel];
        int n = (int)bd.arg;
        bool show_status = false;
        switch (bd.act) {
            case A_SCENE:
                if (n < 1 || n > NSC || !scenes[n - 1].valid) { printf("scene %d is empty\n", n); break; }
                pending = n - 1; pending_go = false; cue_custom = false;
                for (int i = 0; i < NL; i++) { copy_params(cue[i], scenes[n - 1].l[i]); cue[i].last_clip = -1; cue[i].last_frame = -1; }
                cue_fb = scenes[n - 1].fb;
                printf("scene %d staged and previewed (%s, %g beats): the edit keys now change it, Enter takes it live on the next bar\n", n, TRANS_N[trans_mode_sel], LEN_V[trans_len_i]);
                toast("SCENE " + std::to_string(n) + " STAGED");
                break;
            case A_CUE_LIVE:
                for (int i = 0; i < NL; i++) { copy_params(cue[i], layers[i]); cue[i].last_clip = -1; cue[i].last_frame = -1; }
                cue_fb = fbi; cue_custom = true; pending = -1; pending_go = false;
                printf("the current look is staged: edits change the preview until you take it live\n");
                break;
            case A_CUE_DISPLAY: {
                static const char* PN[4] = { "auto", "picture in picture", "full screen", "off" };
                preview_mode = (preview_mode + 1) % 4;
                printf("preview on the LCD: %s\n", PN[preview_mode]);
                break;
            }
            case A_SCENE_GO: start_transition(n - 1, trans_mode_sel, LEN_V[trans_len_i]); break;
            case A_SCENE_SAVE: {
                int sc = n - 1;
                if (sc < 0 || sc >= NSC) break;
                scenes[sc].valid = true;
                for (int i = 0; i < NL; i++) copy_params(scenes[sc].l[i], tgt[i]);
                scenes[sc].fb = tgt == cue ? cue_fb : fbi;
                mkdir(scenes_dir.c_str(), 0755);
                char p[512];
                snprintf(p, sizeof p, "%s/%02d.scene", scenes_dir.c_str(), sc + 1);
                bool saved = save_scene(p, scenes[sc], loops);
                printf("scene %d saved%s\n", sc + 1, saved ? "" : " (file write failed)");
                if (saved) { link_send("toast\tSCENE " + std::to_string(sc + 1) + " SAVED"); toast("SCENE " + std::to_string(sc + 1) + " SAVED"); }
                break;
            }
            case A_CLIP: case A_CLIP2: case A_CLIP3: {   // slot N of this bank, or of the next two (shift and sym on the clip keys)
                int rel = bd.act == A_CLIP ? 0 : (bd.act == A_CLIP2 ? 1 : 2);
                int banks = std::max(1, ((int)loops.size() + 9) / 10);
                int idx = ((clip_bank + rel) % banks) * 10 + (n - 1);
                if (idx < 0 || idx >= (int)loops.size()) { printf("no clip in slot %d of bank %d\n", n, clip_bank + 1); break; }
                l.clip = idx;
                show_status = true;
                break;
            }
            case A_LAYER: sel = std::max(0, std::min(NL - 1, n - 1)); show_status = true; break;
            case A_LAYER_NEXT: case A_LAYER_PREV: {
                if (lcd_view == 4) {   // in the settings view the arrows move through the items
                    int ns = (int)settings.size();
                    if (ns > 0) settings_sel = (settings_sel + (bd.act == A_LAYER_NEXT ? 1 : ns - 1)) % ns;
                    break;
                }
                if (lcd_view == 3) break;
                sel = (sel + (bd.act == A_LAYER_NEXT ? 1 : NL - 1)) % NL;
                show_status = true;
                break;
            }
            case A_BANK_NEXT: case A_BANK_PREV: {
                if (lcd_view == 4) {   // and change the value
                    if (!settings.empty()) { settings[settings_sel].change(bd.act == A_BANK_NEXT ? 1 : -1); save_config(); toast(settings[settings_sel].name + " -> " + settings[settings_sel].get()); }
                    break;
                }
                if (lcd_view == 3) {   // in the key guide they turn the page
                    int gp = std::max(1, ((int)guide_lines.size() + 25) / 26);
                    guide_page = (guide_page + (bd.act == A_BANK_NEXT ? 1 : gp - 1)) % gp;
                    break;
                }
                int banks = ((int)loops.size() + 9) / 10;
                clip_bank = (clip_bank + (bd.act == A_BANK_NEXT ? 1 : banks - 1)) % std::max(1, banks);
                printf("clip bank %d of %d\n", clip_bank + 1, banks);
                break;
            }
            case A_OPACITY_UP: l.opacity = std::min(1.0f, l.opacity + 0.1f); show_status = true; break;
            case A_OPACITY_DOWN: l.opacity = std::max(0.0f, l.opacity - 0.1f); show_status = true; break;
            case A_SOLO_LAYER: {
                const int target = n - 1;
                if (target < 0 || target >= NL) break;
                if (!solo_active) {
                    for (int i = 0; i < NL; ++i) solo_saved_muted[i] = layer_muted[i];
                    solo_active = true;
                }
                for (int i = 0; i < NL; ++i) layer_muted[i] = (i != target);
                sel = target;
                toast("SOLO L" + std::to_string(target + 1));
                show_status = true;
                break;
            }
            case A_SOLO_RESTORE:
                if (solo_active) {
                    for (int i = 0; i < NL; ++i) layer_muted[i] = solo_saved_muted[i];
                    solo_active = false;
                    toast("PREVIOUS MIX RESTORED");
                    show_status = true;
                }
                break;
            case A_MUTE_LAYER:
                // A manual mute while soloed becomes part of the restored mix.
                if (solo_active) solo_saved_muted[sel] = !solo_saved_muted[sel];
                else layer_muted[sel] = !layer_muted[sel];
                toast("L" + std::to_string(sel + 1) + (solo_active ? (solo_saved_muted[sel] ? " MUTED ON RESTORE" : " UNMUTED ON RESTORE") : (layer_muted[sel] ? " MUTED" : " UNMUTED")));
                show_status = true;
                break;
            case A_BLEND: l.blend ^= 1; show_status = true; break;
            case A_FX: case A_FX_BACK: {
                int d = bd.act == A_FX ? 1 : -1;
                switch (n) {
                    case 0: l.dither = !l.dither; break;
                    case 1: l.pixel = (l.pixel + 4 + d) % 4; break;
                    case 2: l.chroma = (l.chroma + 4 + d) % 4; break;
                    case 3: l.cycle = !l.cycle; break;
                    case 4: l.mono = (l.mono + 5 + d) % 5; break;
                    case 5: l.kal = (l.kal + 4 + d) % 4; break;
                    case 6: l.glitch = (l.glitch + 4 + d) % 4; break;
                    case 7: l.key = (l.key + 4 + d) % 4; break;
                case 8: l.invert = !l.invert; break;
                case 9: l.posterize = (l.posterize + 4 + d) % 4; break;
                case 10: l.strobe = (l.strobe + 4 + d) % 4; break;
                    default: break;
                }
                show_status = true;
                break;
            }
            case A_FX_RESET:
            l.dither = l.cycle = l.invert = false;
            l.pixel = l.chroma = l.mono = l.kal = l.glitch = l.key = l.posterize = l.strobe = 0;
            show_status = true;
            break;
        case A_FEEDBACK:
                if (tgt == cue) cue_fb = (cue_fb + 1) % 4; else { fbi = (fbi + 1) % 4; fb_clear = true; }
                show_status = true;
                break;
            case A_SCAN: scan = !scan; show_status = true; break;
            case A_COMMIT:
                if (!(pending >= 0 || cue_custom)) printf("nothing staged (digit keys stage a scene, Ctrl+Enter stages the current look)\n");
                else { pending_go = true; printf("the staged look goes live on the next bar\n"); toast("CUE ARMED NEXT BAR"); }
                break;
            case A_COMMIT_NOW:
                if (!(pending >= 0 || cue_custom)) printf("nothing staged (digit keys stage a scene, Ctrl+Enter stages the current look)\n");
                else { take_cue(); toast("CUE TAKEN LIVE"); }
                break;
            case A_CLEAR_STAGED: pending = -1; pending_go = false; cue_custom = false; printf("staged look cleared\n"); break;
            case A_TAP: {
                double t = now_ms();
                if (!taps.empty() && t - taps.back() > 2000) taps.clear();
                taps.push_back(t);
                if (taps.size() > 5) taps.erase(taps.begin());
                if (taps.size() >= 2) bpm = 60000.0 / ((taps.back() - taps.front()) / (taps.size() - 1));
                printf("tempo %.1f bpm\n", bpm);
                break;
            }
            case A_VIEW_NEXT: case A_VIEW_SYSTEM: {   // Tab steps through the live views, Fn+H through guide and settings
                static const int LIVE[3] = { 1, 5, 2 }, SYS[2] = { 3, 4 };
                static const char* NAMES[6] = { "video", "layers", "scenes", "key guide", "settings", "gallery" };
                const int* set = bd.act == A_VIEW_NEXT ? LIVE : SYS;
                int cnt = bd.act == A_VIEW_NEXT ? 3 : 2, pos = -1;
                for (int i = 0; i < cnt; i++) if (set[i] == lcd_view) pos = i;
                lcd_view = set[(pos + 1) % cnt];
                printf("view: %s\n", NAMES[lcd_view]);
                break;
            }
            case A_VIEW_GUIDE: lcd_view = lcd_view == 3 ? 0 : 3; break;
            case A_RANDOM_LAYER: case A_RANDOM_FX: case A_RANDOM_ALL: {
                static const double CHANCE[3] = { 0.15, 0.3, 0.5 };
                auto chance = [&](double p) { return (double)(rng() % 10000) / 10000.0 < p; };
                auto combo = [&](Layer& lay, bool new_clip) {
                    int pool = real_loops + (rand_cam && cam_idx >= 0 ? 1 : 0);
                    if (new_clip && pool > 0) lay.clip = (int)(rng() % pool);
                    double p = CHANCE[rand_fx];
                    lay.dither = chance(p); lay.cycle = chance(p);
                    lay.pixel = chance(p) ? 1 + (int)(rng() % 3) : 0;
                    lay.chroma = chance(p) ? 1 + (int)(rng() % 3) : 0;
                    lay.mono = chance(p * 0.7) ? 1 + (int)(rng() % 4) : 0;
                    lay.kal = chance(p) ? 1 + (int)(rng() % 3) : 0;
                    lay.glitch = chance(p) ? 1 + (int)(rng() % 3) : 0;
                    lay.key = chance(p * 0.6) ? 1 + (int)(rng() % 3) : 0;
                    lay.invert = chance(p);
                    lay.posterize = chance(p) ? 1 + (int)(rng() % 3) : 0;
                    lay.strobe = chance(p * 0.3) ? 1 + (int)(rng() % 3) : 0;
                    lay.blend = chance(0.4) ? 1 : 0;
                };
                if (bd.act == A_RANDOM_ALL) {
                    for (int i = 0; i < NL; i++) {
                        combo(tgt[i], true);
                        tgt[i].opacity = i == 0 ? 1.0f : (chance(0.25) ? 0.0f : 0.35f + (float)(rng() % 650) / 1000.0f);
                        if (i == 0) tgt[i].blend = 0;   // the bottom layer always covers the output
                    }
                    int& fbt = tgt == cue ? cue_fb : fbi;
                    if (chance(0.25)) { fbt = 1 + (int)(rng() % 3); if (tgt != cue) fb_clear = true; } else if (fbt) { fbt = 0; if (tgt != cue) fb_clear = true; }
                    printf("random combo on all layers\n");
                } else {
                    combo(l, bd.act == A_RANDOM_LAYER);
                    printf("random %s on layer %d\n", bd.act == A_RANDOM_LAYER ? "clip and effects" : "effects", sel + 1);
                }
                show_status = true;
                break;
            }
            case A_CAMERA:
                if (cam_idx < 0) printf("no camera available\n");
                else { l.clip = cam_idx; show_status = true; }
                break;
            case A_BACK:   // a short Esc press goes back one level, like the launcher apps
                if (ui_hide) { ui_hide = false; printf("interface shown\n"); }
                else if (lcd_view != 0) { lcd_view = 0; printf("back to the video view\n"); }
                else if (pending >= 0 || cue_custom) { pending = -1; pending_go = false; cue_custom = false; printf("staged look cleared\n"); }
                else {
                    blackout = !blackout;
                    if (blackout) { mix_on = false; pending = -1; pending_go = false; cue_custom = false; }
                    printf("output %s\n", blackout ? "black, mix stopped (press Esc again to restore)" : "restored");
                }
                break;
            case A_PREVIEW_FULL: ui_hide = !ui_hide; printf("full-screen preview %s\n", ui_hide ? "on" : "off"); break;
            case A_PANIC:
                blackout = !blackout;
                if (blackout) { mix_on = false; pending = -1; pending_go = false; cue_custom = false; }
                printf("panic: output %s%s\n", blackout ? "black, mix stopped" : "restored", blackout ? " (press again to restore)" : "");
                break;
            case A_BLACKOUT: blackout = !blackout; printf("blackout %s\n", blackout ? "on" : "off"); toast(std::string("BLACKOUT -> ") + (blackout ? "ON" : "OFF")); break;
            case A_TRANS_TYPE: trans_mode_sel = std::max(0, std::min(5, n)); printf("transition: %s, %g beats\n", TRANS_N[trans_mode_sel], LEN_V[trans_len_i]); toast(std::string("TRANSITION -> ") + TRANS_N[trans_mode_sel]); break;
            case A_TRANS_LEN: {
                int best = 0;
                for (int i = 1; i < 5; i++) if (fabs(LEN_V[i] - bd.arg) < fabs(LEN_V[best] - bd.arg)) best = i;
                trans_len_i = best;
                printf("transition: %s, %g beats\n", TRANS_N[trans_mode_sel], LEN_V[trans_len_i]);
                break;
            }
            case A_RESYNC: beat = (floor(beat / 4.0) + 1) * 4.0; printf("downbeat re-synced\n"); break;
            case A_MIX_TOGGLE:
                if (mix_mode == "manual") { toast("MANUAL MIX: USE PREV/NEXT"); break; }
                mix_on = !mix_on;
                if (mix_on && !mix_assisted) { mix_idx = -1; mix_bars_left = 1; }
                printf("mix %s (%zu entries)\n", mix_on ? "on, starts on the next bar" : "off", mix.size());
                break;
            case A_MIX_PREV: case A_MIX_NEXT: {
                if (mix.empty()) break;
                int cnt = (int)mix.size(), d = bd.act == A_MIX_NEXT ? 1 : -1;
                int ni = mix_idx < 0 ? (d > 0 ? 0 : cnt - 1) : (mix_idx + d + cnt) % cnt;
                finish_transition_now();
                mix_idx = ni;
                const MixEntry& e = mix[ni];
                printf("mix entry %d of %d\n", ni + 1, cnt);
                start_transition(e.scene, e.mode, e.beats);
                mix_bars_left = e.bars;
                break;
            }
            case A_BPM: bpm = std::max(30.0, std::min(300.0, bpm + bd.arg)); printf("tempo %.1f bpm\n", bpm); toast("TEMPO -> " + std::to_string((int)std::round(bpm)) + " BPM"); break;
            case A_BRIGHTNESS:
                master_bright = (float)std::max(0.0, std::min(1.0, master_bright + bd.arg));
                printf("brightness %d%%\n", (int)(master_bright * 100 + 0.5));
                toast("BRIGHTNESS " + std::to_string((int)(master_bright * 100 + 0.5)) + "%");
                break;
            case A_LCD_RATE: lcd_div = lcd_div % 3 + 1; printf("lcd refresh 1/%d\n", lcd_div); toast("LCD RATE -> 1/" + std::to_string(lcd_div)); break;
            case A_RELOAD: keymap = load_keymap_file(); break;
            case A_QUIT: g_quit = 1; break;
            default: break;
        }
        // Publish absolute post-action values. Random commands must never be
        // re-randomized on the slave. Keep staged cue and live state distinct.
        if (forward_local) {
            if (bd.act == A_SCENE && pending >= 0 && pending != pending_before)
                slave_forward.enqueue("scene", pending + 1);
            else if (bd.act == A_CUE_LIVE)
                slave_forward.enqueue("cue_live", 0);
            else if (bd.act == A_COMMIT && !go_before && pending_go)
                slave_forward.enqueue("commit", 0);
            else if (bd.act == A_COMMIT_NOW &&
                     (pending_before >= 0 || cue_before) && pending < 0 && !cue_custom)
                slave_forward.enqueue("commit_now", 0);
            else if (bd.act != A_SCENE && bd.act != A_COMMIT &&
                     bd.act != A_COMMIT_NOW && bd.act != A_SCENE_GO) {
                const bool is_cue = pending >= 0 || cue_custom;
                Layer* after = is_cue ? cue : layers;
                const char* prefix = is_cue ? "cue_" : "live_";
                const char* fxnames[11] = {"dither","pixel","chroma","cycle",
                                          "mono","kal","glitch","key","invert","posterize","strobe"};
                auto fxval = [](const Layer& x,int k)->int {
                    switch(k) {case 0:return x.dither;case 1:return x.pixel;
                      case 2:return x.chroma;case 3:return x.cycle;
                      case 4:return x.mono;case 5:return x.kal;
                      case 6:return x.glitch;case 7:return x.key;
                      case 8:return x.invert;case 9:return x.posterize;default:return x.strobe;}
                };
                for(int i=0;i<NL;i++) {
                    const Layer& a=after[i];const Layer& b=before_layers[i];
                    auto emit=[&](const std::string& key,int val) {
                        slave_forward.enqueue((std::string(prefix)+key).c_str(),i*1000+val);
                    };
                    if(a.clip!=b.clip && a.clip>=0 && a.clip<real_loops)
                        emit("clip",a.clip);
                    if(fabsf(a.opacity-b.opacity)>0.0001f)
                        emit("opacity",std::max(0,std::min(100,(int)lroundf(a.opacity*100.f))));
                    if(a.blend!=b.blend)emit("blend",a.blend);
                    for(int k=0;k<11;k++)if(fxval(a,k)!=fxval(b,k))
                        emit(fxnames[k],fxval(a,k));
                    if(layer_muted[i]!=before_muted[i])
                        slave_forward.enqueue("state_mute",i*1000+(layer_muted[i]?1:0));
                }
                if (sel != edit_layer_before) slave_forward.enqueue("layer",sel+1);
            }
        }
        if (forward_local && (bd.act==A_RANDOM_LAYER || bd.act==A_RANDOM_FX ||
                              bd.act==A_RANDOM_ALL)) snapshot_pending=true;
        if (show_status) status();
        if (show_status) {
            const Layer& shown = ((pending >= 0 || cue_custom) ? cue : layers)[sel];
            std::string prefix = (pending >= 0 || cue_custom) ? "CUE " : "LIVE ";
            if (bd.act == A_CLIP || bd.act == A_CLIP2 || bd.act == A_CLIP3 || bd.act == A_CAMERA)
                toast(prefix + "L" + std::to_string(sel + 1) + " CLIP " + loops[shown.clip].name);
            else if (bd.act == A_LAYER || bd.act == A_LAYER_NEXT || bd.act == A_LAYER_PREV)
                toast("LAYER " + std::to_string(sel + 1));
            else if (bd.act == A_MUTE_LAYER) { /* specific mute toast already set */ }
            else if (bd.act == A_BLEND)
                toast(prefix + "L" + std::to_string(sel + 1) + " BLEND " + (shown.blend ? "ADD" : "ALPHA"));
            else if (bd.act == A_OPACITY_UP || bd.act == A_OPACITY_DOWN)
                toast(prefix + "L" + std::to_string(sel + 1) + " OPACITY " + std::to_string((int)(shown.opacity * 100)) + "%");
            else if (bd.act == A_FX || bd.act == A_FX_BACK) {
                int amount = 0;
                switch (n) {
                    case 0: amount = shown.dither; break;
                    case 1: amount = shown.pixel; break;
                    case 2: amount = shown.chroma; break;
                    case 3: amount = shown.cycle; break;
                    case 4: amount = shown.mono; break;
                    case 5: amount = shown.kal; break;
                    case 6: amount = shown.glitch; break;
                    case 7: amount = shown.key; break;
                    case 8: amount = shown.invert; break;
                    case 9: amount = shown.posterize; break;
                    case 10: amount = shown.strobe; break;
                }
                toast(prefix + "L" + std::to_string(sel + 1) + " " + FX_NAMES[std::max(0, std::min(10, n))]
                      + " -> " + (amount ? ("LEVEL " + std::to_string(amount)) : "OFF"));
            } else if (bd.act == A_FX_RESET)
                toast(prefix + "L" + std::to_string(sel + 1) + " FX RESET");
            else if (bd.act == A_FEEDBACK)
                toast(prefix + "FEEDBACK -> " + std::to_string(tgt == cue ? cue_fb : fbi));
            else if (bd.act == A_SCAN)
                toast(std::string("SCANLINES -> ") + (scan ? "ON" : "OFF"));
            else if (bd.act == A_SOLO_LAYER || bd.act == A_SOLO_RESTORE) { /* specific toast already set */ }
            else if (bd.act == A_RANDOM_LAYER)
                toast(prefix + "L" + std::to_string(sel + 1) + " CLIP + FX RANDOM");
            else if (bd.act == A_RANDOM_FX)
                toast(prefix + "L" + std::to_string(sel + 1) + " FX RANDOM");
            else if (bd.act == A_RANDOM_ALL)
                toast(prefix + "ALL LAYERS RANDOM");
            else toast(prefix + "CONTROL CHANGED");
        }
    };
    // Web and keyboard share the same action handler. No network thread touches GL state.
    VjWeb web;
    if (web_enable) {
        if (!web.start(web_port, web_lan, web_token))
            fprintf(stderr, "web disabled: bind failed or --web-lan needs a token of 12+ characters\n");
        else printf("web control: http://%s:%d (LAN requires --web-token)\n", web_lan ? "DEVICE-IP" : "127.0.0.1", web_port);
    }
    auto web_action = [&](const std::string& name, int n) -> bool {
        if (name == "sync_take_next_bar") {
            if (n < 1 || n > NSC || !scenes[n - 1].valid ||
                sync_scene >= 0 || trans_active || paused) return false;
            sync_scene = n - 1;
            sync_target_beat = (floor(beat / 4.0) + 1.0) * 4.0;
            ++sync_sequence;
            printf("sync local: scene %d scheduled for beat %.0f (seq %llu)\n",
                   n, sync_target_beat, (unsigned long long)sync_sequence);
            return true;
        }
        // Absolute state commands: n = layer_index*1000 + value.
        // Separate live and cue targets prevent unintended edits to output.
        if (name.rfind("live_",0)==0 || (name.rfind("cue_",0)==0 && name!="cue_live") || name=="state_mute") {
            const int li=n/1000, val=n%1000;
            if(n<0 || li<0 || li>=NL) return false;
            if(name=="state_mute") {
                if(val>1)return false;
                layer_muted[li]=val!=0;
                printf("remote: mute layer=%d value=%d applied\n",li+1,val);
                fflush(stdout);
                return true;
            }
            const bool target_cue=name.rfind("cue_",0)==0;
            if(target_cue && !(pending>=0 || cue_custom))return false;
            Layer& dest=(target_cue?cue:layers)[li];
            const std::string key=name.substr(target_cue?4:5);
            if(key=="clip") {if(val>=real_loops)return false;dest.clip=val;dest.last_clip=-1;dest.last_frame=-1;}
            else if(key=="opacity") {if(val>100)return false;dest.opacity=val/100.f;}
            else if(key=="blend") {if(val>1)return false;dest.blend=val;}
            else if(key=="dither") {if(val>1)return false;dest.dither=val;}
            else if(key=="pixel") {if(val>3)return false;dest.pixel=val;}
            else if(key=="chroma") {if(val>3)return false;dest.chroma=val;}
            else if(key=="cycle") {if(val>1)return false;dest.cycle=val;}
            else if(key=="mono") {if(val>4)return false;dest.mono=val;}
            else if(key=="kal") {if(val>3)return false;dest.kal=val;}
            else if(key=="glitch") {if(val>3)return false;dest.glitch=val;}
            else if(key=="key") {if(val>3)return false;dest.key=val;}
            else if(key=="invert") {if(val>1)return false;dest.invert=val;}
            else if(key=="posterize") {if(val>3)return false;dest.posterize=val;}
            else if(key=="strobe") {if(val>3)return false;dest.strobe=val;}
            else return false;
            printf("remote: %s layer=%d value=%d applied\n",name.c_str(),li+1,val);
            fflush(stdout);
            return true;
        }
        static const std::map<std::string, Act> allowed = {
            {"scene",A_SCENE},{"scene_save",A_SCENE_SAVE},{"layer",A_LAYER},{"commit",A_COMMIT},
            {"commit_now",A_COMMIT_NOW},{"clear_staged",A_CLEAR_STAGED},{"cue_live",A_CUE_LIVE},
            {"tap",A_TAP},{"bpm",A_BPM},{"mix_toggle",A_MIX_TOGGLE},
            {"mix_prev",A_MIX_PREV},{"mix_next",A_MIX_NEXT},{"blackout",A_BLACKOUT},
            {"bank_next",A_BANK_NEXT},{"bank_prev",A_BANK_PREV},
            {"feedback",A_FEEDBACK},{"scan",A_SCAN},{"fx",A_FX},{"fx_reset",A_FX_RESET},
            {"random_layer",A_RANDOM_LAYER},{"random_fx",A_RANDOM_FX},{"random_all",A_RANDOM_ALL},
            {"mute_at",A_MUTE_LAYER},{"clip_index",A_CLIP},{"clip_slot",A_CLIP},{"opacity_set",A_OPACITY_UP}
        };
        auto it=allowed.find(name);if(it==allowed.end())return false;
        if ((name=="scene"||name=="scene_save")&&(n<1||n>NSC))return false;
        if ((name=="layer"||name=="mute_at")&&(n<1||n>NL))return false;
        if (name=="clip_index"&&(n<0||n>=(int)loops.size()))return false;
        if (name=="clip_slot"&&(n<1||n>20))return false;
        if (name=="fx"&&(n<0||n>10))return false;
        if (name=="bpm"&&(n < -10 || n > 10))return false;
        if (name=="opacity_set"&&(n<0||n>=NL*101||n%101>100))return false;
        if (name=="bank_next" || name=="bank_prev") {
            int banks=std::max(1,((int)loops.size()+9)/10);
            clip_bank=(clip_bank+(name=="bank_next"?1:banks-1))%banks;
            toast("CLIP BANK " + std::to_string(clip_bank+1) + "/" + std::to_string(banks));
            return true;
        }
        if (name=="mute_at") sel=n-1;
        if (name=="opacity_set") {
            int layer=n/101;float value=(n%101)/100.f;
            Layer* target=(pending>=0||cue_custom)?cue:layers;
            target[layer].opacity=value;
            toast(std::string(target==cue?"CUE ":"LIVE ")+"L"+std::to_string(layer+1)+" OPACITY -> "+std::to_string((int)(value*100))+"%");
            return true;
        }
        if (name=="clip_slot") {
            int index=clip_bank*10+n-1;
            if(index<0||index>=(int)loops.size())return false;
            n=index;
        }
        if (name=="clip_index" || name=="clip_slot") {
            Layer* target=(pending>=0||cue_custom)?cue:layers;
            target[sel].clip=n;target[sel].last_clip=-1;target[sel].last_frame=-1;
            toast("L"+std::to_string(sel+1)+" CLIP -> "+loops[n].name);
            return true;
        }
        Binding bd;bd.act=it->second;bd.arg=n;
        action_from_web = true;
        do_action(bd);
        action_from_web = false;
        printf("remote: action %s n=%d accepted\n",name.c_str(),n);
        fflush(stdout);
        return true;
    };
    auto escape_json=[](const std::string& x){std::string o;for(unsigned char c:x){if(c=='"'||c=='\\')o+='\\';if(c>=32&&c<127)o+=(char)c;else if(c<32)o+=' ';}return o;};
    auto web_status=[&]()->std::string {
        std::ostringstream j;
        const Layer* active=(pending>=0||cue_custom)?cue:layers;
        j<<"{\"bpm\":"<<bpm<<",\"layer\":"<<sel+1<<",\"cue\":"<<pending+1
         <<",\"live\":"<<live_scene+1<<",\"mix\":"<<(mix_on?"true":"false")
         <<",\"blackout\":"<<(blackout?"true":"false")<<",\"local\":"<<(web_token.empty()?"true":"false")
         <<",\"set\":\""<<escape_json(loop_set.empty()?"default":loop_set)<<"\""
         <<",\"clip_bank\":"<<clip_bank+1<<",\"clip_banks\":"<<((loops.size()+9)/10)
         <<",\"mix_mode\":\""<<mix_mode<<"\""
         <<",\"mix_index\":"<<mix_idx+1<<",\"mix_total\":"<<mix.size()
         <<",\"mix_bars_left\":"<<mix_bars_left;
        j<<",\"layers\":[";
        for(int i=0;i<NL;i++){
            if (i) j << ',';
            const Layer& l = active[i];
            j<<"{\"opacity\":"<<l.opacity<<",\"muted\":"<<(layer_muted[i]?"true":"false")
             <<",\"name\":\""<<escape_json(l.clip>=0&&l.clip<(int)loops.size()?loops[l.clip].name:"EMPTY")<<"\"}";
        }
        const Layer& l=active[sel];
        j<<"],\"effects\":["<<int(l.dither)<<','<<l.pixel<<','<<l.chroma<<','<<int(l.cycle)<<','<<l.mono<<','<<l.kal<<','<<l.glitch<<','<<l.key<<','<<int(l.invert)<<','<<l.posterize<<','<<l.strobe<<"],\"clips\":[";
        for(size_t i=0;i<loops.size();i++){if(i)j<<',';j<<'"'<<escape_json(loops[i].name)<<'"';}
        j<<"]";
        j<<",\"sync_local\":{\"v\":1,\"beat\":"<<beat
         <<",\"pending_scene\":"<<(sync_scene + 1)
         <<",\"target_beat\":"<<sync_target_beat
         <<",\"sequence\":"<<sync_sequence<<"}";
        if (slave_snapshot) {
            j<<",\"slave_snapshot\":{\"v\":1,\"at_beat\":"<<beat
             <<",\"scene\":"<<live_scene+1<<",\"cue\":"<<pending+1
             <<",\"bpm\":"<<bpm<<",\"set\":\""<<escape_json(loop_set.empty()?"default":loop_set)<<"\"}";
        }
        j<<"}";return j.str();
    };
    std::string web_monitor;
    auto web_image=[&](int index)->std::string {
        if(index<0)return web_monitor;
        if(index>=(int)loops.size())return {};
        const Loop& l=loops[index];
        return l.thumb.size()==58*32?vj_bmp(l.thumb.data(),58,32):std::string();
    };
    // Optional 8Encoder event bridge: nonblocking FIFO, never owns the I2C bus.
    // A hardware adapter can write: TURN channel delta, PRESS channel.
    int encoder_fd=-1;
    std::string encoder_buf;
    if (!encoder_pipe.empty()) {
        encoder_fd=open(encoder_pipe.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC);
        if(encoder_fd<0)fprintf(stderr,"8Encoder bridge unavailable: %s\n",strerror(errno));
        else printf("8Encoder event bridge: %s\n",encoder_pipe.c_str());
    }
    auto encoder_poll=[&](){
        if(encoder_fd<0)return;
        char tmp[256];ssize_t n=read(encoder_fd,tmp,sizeof(tmp));
        if(n>0)encoder_buf.append(tmp,(size_t)n);
        if(encoder_buf.size()>1024)encoder_buf.clear();
        for(int i=0;i<12;i++){
            size_t e=encoder_buf.find('\n');if(e==std::string::npos)break;
            std::string line=encoder_buf.substr(0,e);encoder_buf.erase(0,e+1);
            std::istringstream in(line);std::string cmd;int channel=0,delta=0;
            if(!(in>>cmd>>channel)||channel<1||channel>8)continue;
            if(cmd=="TURN" && in>>delta && delta>=-16 && delta<=16){
                if(channel<=4){int old=sel;sel=channel-1;
                    Layer* target=(pending>=0||cue_custom)?cue:layers;
                    target[sel].opacity=std::max(0.f,std::min(1.f,target[sel].opacity+delta*.02f));
                    toast("ENC "+std::to_string(channel)+" OPACITY -> "+std::to_string((int)(target[sel].opacity*100))+"%");sel=old;
                }else if(channel==5){Binding b;b.act=A_FX;b.arg=1;sel=std::max(0,std::min(NL-1,sel));for(int k=0;k<std::abs(delta);k++){b.act=delta>0?A_FX:A_FX_BACK;do_action(b);}}
                else if(channel==6){for(int k=0;k<std::abs(delta);k++){Binding b;b.act=A_TRANS_LEN;b.arg=LEN_V[(trans_len_i+(delta>0?1:4))%5];do_action(b);}}
                else if(channel==7){Binding b;b.act=A_BRIGHTNESS;b.arg=delta*.025;do_action(b);}
                else {Binding b;b.act=A_BPM;b.arg=delta;do_action(b);}
            }else if(cmd=="PRESS"){
                if(channel<=4){int old=sel;sel=channel-1;Binding b;b.act=A_MUTE_LAYER;do_action(b);sel=old;}
                else if(channel==8){Binding b;b.act=A_TAP;do_action(b);}
            }
        }
    };
    auto handle_key = [&](int code, int mods) {
        int m = layer_only(code) ? (mods & ~(M_FN | M_SYM)) : mods;
        auto it = keymap.find({ code, m });
        if (it == keymap.end()) { printf("unbound: %s (code %d), modifiers %d\n", key_name(code).c_str(), code, mods); return; }
        do_action(it->second);
    };

    {
        static const int FPS_V[5] = { 15, 24, 30, 60, 0 };
        if (runtime.mode == vjzero::Mode::Cardputer) {
            settings.push_back({ "SLAVE CONTROL", [&]() {
                return std::string(slave_enabled ? "ON / RESTART" : "OFF / RESTART");
            }, [&](int) { slave_enabled = !slave_enabled; } });
            settings.push_back({ "SLAVE ADDRESS", [&]() {
                return slave_host.empty() ? std::string("ENTER TO EDIT") : slave_host + " / ENTER";
            }, [&](int) { toast("PRESS ENTER TO EDIT SLAVE ADDRESS"); } });
            settings.push_back({ "SLAVE TOKEN", [&]() {
                return slave_token.empty() ? std::string("NOT SET / ENTER") : std::string("******** / ENTER");
            }, [&](int) { toast("PRESS ENTER TO EDIT SLAVE TOKEN"); } });
            settings.push_back({ "SLAVE LINK", [&]() {
                if (!slave_enabled) return std::string("OFF");
                if (slave_forward.successes() == 0)
                    return slave_forward.errors() ? std::string("NO RESPONSE") : std::string("WAITING FOR ACTION");
                return std::string("OK ") + std::to_string(slave_forward.successes()) +
                       " ERR " + std::to_string(slave_forward.errors()) +
                       " DROP " + std::to_string(slave_forward.dropped());
            }, [&](int) {} });
            settings.push_back({ "SLAVE PORT", [&]() {
                return std::to_string(slave_port) + " / RESTART";
            }, [&](int d) { slave_port = std::max(1024, std::min(65535, slave_port + d)); } });
        }
        settings.push_back({ "HDMI OUTPUT", [&]() { return std::string(hdmi_saved ? "ON / RESTART" : "OFF / RESTART"); },
                             [&](int) { hdmi_saved = !hdmi_saved; } });
        settings.push_back({ "HDMI MODE", [&]() { return std::to_string(hdmi_width) + "X" + std::to_string(hdmi_height) + " / RESTART"; },
                             [&](int) { if (hdmi_width == 1280) { hdmi_width = 1920; hdmi_height = 1080; }
                                        else { hdmi_width = 1280; hdmi_height = 720; } } });
        settings.push_back({ "HDMI REFRESH", [&]() { return std::to_string(hdmi_hz) + "HZ / RESTART"; },
                             [&](int) { hdmi_hz = hdmi_hz == 60 ? 30 : 60; } });
        settings.push_back({ "LCD REFRESH", [&]() { return "1/" + std::to_string(lcd_div); }, [&](int d) { lcd_div = std::max(1, std::min(3, lcd_div + d)); } });
        settings.push_back({ "FRAME CAP", [&]() { return fps_cap > 0 ? std::to_string(fps_cap) + " FPS" : std::string(headless ? "AUTO 30" : "VSYNC"); },
                             [&](int d) { int i = 4; for (int k = 0; k < 5; k++) if (FPS_V[k] == fps_cap) i = k; fps_cap = FPS_V[(i + 5 + d) % 5]; } });
        settings.push_back({ "UI DIM", [&]() { return std::to_string(ui_dim) + " OF 4"; }, [&](int d) { ui_dim = std::max(0, std::min(4, ui_dim + d)); } });
        settings.push_back({ "BRIGHTNESS", [&]() { return std::to_string((int)(master_bright * 100 + 0.5)) + "%"; },
                             [&](int d) { master_bright = (float)std::max(0.1, std::min(1.0, master_bright + 0.1 * d)); } });
        settings.push_back({ "TEMPO", [&]() { char t[32]; snprintf(t, sizeof t, "%.1f BPM", bpm); return std::string(t); },
                             [&](int d) { bpm = std::max(30.0, std::min(300.0, bpm + d)); } });
        settings.push_back({ "TRANSITION", [&]() { return upper_str(TRANS_N[trans_mode_sel]); }, [&](int d) { trans_mode_sel = (trans_mode_sel + 6 + d) % 6; } });
        settings.push_back({ "TRANSITION LENGTH", [&]() { char t[32]; snprintf(t, sizeof t, "%g BEATS", LEN_V[trans_len_i]); return std::string(t); },
                             [&](int d) { trans_len_i = (trans_len_i + 5 + d) % 5; } });
        if (cam_idx >= 0) settings.push_back({ "CAMERA ORIENTATION", [&]() { static const char* v[] = { "NORMAL", "MIRROR", "ROTATE 180", "FLIP VERTICAL" }; return std::string(v[cam.orientation]); }, [&](int d) { cam.orientation = (cam.orientation + 4 + d) % 4; } });
        if (cam_idx >= 0) settings.push_back({ "CAMERA MIRROR", [&]() { return std::string(cam.mirror ? "ON" : "OFF"); }, [&](int) { cam.mirror = !cam.mirror; } });
        settings.push_back({ "STAGED PREVIEW", [&]() { static const char* N[4] = { "AUTO", "SMALL PICTURE", "FULL SCREEN", "OFF" }; return std::string(N[preview_mode]); },
                             [&](int d) { preview_mode = (preview_mode + 4 + d) % 4; } });
        settings.push_back({ "RANDOM EFFECTS", [&]() { static const char* N[3] = { "FEW", "SOME", "MANY" }; return std::string(N[rand_fx]); },
                             [&](int d) { rand_fx = (rand_fx + 3 + d) % 3; } });
        if (cam_idx >= 0) settings.push_back({ "RANDOM CAMERA", [&]() { return std::string(rand_cam ? "CAN APPEAR" : "NEVER"); }, [&](int) { rand_cam = !rand_cam; } });
        settings.push_back({ "SPLASH SCREEN", [&]() { char t[32]; snprintf(t, sizeof t, "%g SECONDS", splash_s); return std::string(splash_s > 0 ? t : "OFF"); },
                             [&](int d) { static const double SP_V[4] = { 0, 1.5, 2.5, 4 }; int i = 2; for (int k = 0; k < 4; k++) if (SP_V[k] == splash_s) i = k; splash_s = SP_V[(i + 4 + d) % 4]; } });
        auto settings_group = [](const std::string& name) {
            if (name == "TEMPO" || name == "TRANSITION" || name == "TRANSITION LENGTH" || name == "STAGED PREVIEW") return 0;
            if (name == "RANDOM EFFECTS" || name == "RANDOM CAMERA") return 1;
            if (name == "CAMERA ORIENTATION" || name == "CAMERA MIRROR") return 2;
            if (name.rfind("SLAVE ", 0) == 0) return 4;
            return 3; // Display, HDMI, LCD, performance and UI options
        };
        std::stable_sort(settings.begin(), settings.end(), [&](const Setting& a, const Setting& b) {
            return settings_group(a.name) < settings_group(b.name);
        });
    }

    // ---- the shell's link: it learns we speak version 2, keeps the screen on, and tells us when we are not in front
    if (const char* e = getenv("GH0ST_SHELL_FD")) {
        int fd = atoi(e);
        if (fd > 2) {
            shell_fd = fd;
            fcntl(shell_fd, F_SETFD, FD_CLOEXEC);
            link_send("hello\t2");
            link_send("awake\t1");
            printf("shell link: connected\n");
        }
    }

    // optional scripted input for testing: lines of "seconds keyspec" (add "hold SECONDS" on esc to test quitting), for example "2.5 ctrl+5"
    struct ScriptEv { double t; int code, mods, kind; };
    std::vector<ScriptEv> script;
    size_t script_i = 0;
    if (!script_path.empty()) {
        std::ifstream sf(script_path);
        std::string ln;
        while (std::getline(sf, ln)) {
            size_t h = ln.find('#');
            if (h != std::string::npos) ln.resize(h);
            std::istringstream is(ln);
            double t;
            std::string spec;
            int code, mods;
            if (is >> t >> spec && parse_keyspec(spec, code, mods)) {
                std::string w;
                double d = 0;
                if ((is >> w >> d) && w == "hold") { script.push_back({ t, code, mods, 1 }); script.push_back({ t + d, code, mods, 2 }); }
                else script.push_back({ t, code, mods, 0 });
            }
        }
        std::sort(script.begin(), script.end(), [](const ScriptEv& x, const ScriptEv& y) { return x.t < y.t; });
        printf("script: %zu key events from %s\n", script.size(), script_path.c_str());
    }

    {   // what the splash screen reports
        char t[96];
        snprintf(t, sizeof t, "%d CLIPS LOADED", real_loops);
        splash_lines.push_back(t);
        splash_lines.push_back(cam_idx >= 0 ? "CAMERA READY (FN+V)" : "NO CAMERA FOUND");
        splash_lines.push_back(kbd.fds.empty() ? "KEYBOARD NOT FOUND" : (from_shell ? "KEYBOARD FROM THE SHELL" : "KEYBOARD READY"));
        if (headless) splash_lines.push_back("OUTPUT: LCD");
        else { snprintf(t, sizeof t, "OUTPUT: LCD + HDMI %dX%d", dw, dh); splash_lines.push_back(t); }
        snprintf(t, sizeof t, "%.0f BPM   %zu KEY BINDINGS", bpm, keymap.size());
        splash_lines.push_back(t);
    }
    while (!g_quit) {
        double fs = now_ms();
        double dt = (fs - last) / 1000.0;
        last = fs;
        const bool splash_on = splash_s > 0 && !splash_skipped && (fs - t0) / 1000.0 < splash_s;

        if (shell_fd >= 0) {
            char mb[8192];
            ssize_t got;
            while ((got = recv(shell_fd, mb, sizeof mb - 1, MSG_DONTWAIT)) > 0) {
                mb[got] = 0;
                std::string verb = mb;
                verb = verb.substr(0, verb.find('\t'));
                if (verb == "pause") {   // another app is in front: draw nothing, read no keys, let go of the camera
                    paused = true;
                    for (int fd : kbd.fds) close(fd);
                    kbd.fds.clear();
                    kbd.mods = 0;
                    esc_down = false;
                    if (cam_idx >= 0 && cam.running) cam.stop_fast();
                    link_send("paused");
                    printf("paused by the shell\n");
                } else if (verb == "resume") {
                    paused = false;
                    if(runtime.mode==vjzero::Mode::Cardputer||explicit_keyboard)evdev_open(kbd,kbd_path,false);
                    printf("resumed\n");
                }
            }
        }
        // Poll only on the render thread, including while paused, without drawing.
        if (web.active()) web.poll(web_status, web_action, web_image);
        encoder_poll();
        if (paused) { last = now_ms(); usleep(30000); continue; }
        if (!headless) {
            SDL_Event ev;
            while (SDL_PollEvent(&ev)) if (ev.type == SDL_QUIT) g_quit = 1;
        }
        if (!paused) {
            struct input_event ie;
            for (int fd : kbd.fds)
                while (read(fd, &ie, sizeof ie) == (ssize_t)sizeof ie) {
                    if (ie.type != EV_KEY || ie.value == 2) continue;
                    int bit = mod_bit(ie.code);
                    if (bit) { if (ie.value) kbd.mods |= bit; else kbd.mods &= ~bit; continue; }
                    if (splash_on && ie.value == 1) { splash_skipped = true; continue; }   // the first key press only dismisses the splash
                    if (slave_text_edit) {
                        if (ie.value != 1) continue;
                        if (ie.code == KEY_ESC) {
                            slave_text_edit = false;
                            slave_edit_buffer.clear();
                            toast("SLAVE EDIT CANCELLED");
                            continue;
                        }
                        if (ie.code == KEY_BACKSPACE) {
                            if (!slave_edit_buffer.empty()) slave_edit_buffer.pop_back();
                        } else if (ie.code == KEY_ENTER) {
                            bool valid = !slave_edit_buffer.empty();
                            if (slave_edit_token) {
                                valid = valid && slave_edit_buffer.size() >= 12 && slave_edit_buffer.size() <= 128;
                                for(char ch:slave_edit_buffer)
                                    if (ch < 33 || ch > 126 || ch == '\r' || ch == '\n') valid = false;
                                if (valid) {
                                    const std::string old = slave_token;
                                    slave_token = slave_edit_buffer;
                                    if (!save_slave_token()) { slave_token = old; valid = false; }
                                }
                            } else {
                                in_addr parsed{};
                                valid = valid && inet_pton(AF_INET,slave_edit_buffer.c_str(),&parsed)==1;
                                if (valid) { slave_host=slave_edit_buffer; save_config(); }
                            }
                            if (valid) {
                                slave_text_edit=false;
                                slave_edit_buffer.clear();
                                toast("SLAVE SETTINGS SAVED / RESTART");
                            } else toast("INVALID INPUT / TRY AGAIN");
                            continue;
                        } else {
                            char ch = 0;
                            const bool shifted = (kbd.mods & 1) != 0;
                            if (ie.code >= KEY_1 && ie.code <= KEY_9) ch = char('1' + ie.code - KEY_1);
                            else if (ie.code == KEY_0) ch='0';
                            else if (ie.code == KEY_DOT) ch='.';
                            else if (ie.code == KEY_MINUS) ch=shifted?'_':'-';
                            else if (ie.code == KEY_SLASH) ch='/';
                            else {
                                static const char* keys="qwertyuiopasdfghjklzxcvbnm";
                                static const int codes[]={KEY_Q,KEY_W,KEY_E,KEY_R,KEY_T,KEY_Y,KEY_U,KEY_I,KEY_O,KEY_P,KEY_A,KEY_S,KEY_D,KEY_F,KEY_G,KEY_H,KEY_J,KEY_K,KEY_L,KEY_Z,KEY_X,KEY_C,KEY_V,KEY_B,KEY_N,KEY_M};
                                for(int i=0;i<26;i++) if(ie.code==codes[i]) { ch=keys[i];break; }
                                if(shifted && ch)ch=(char)toupper((unsigned char)ch);
                            }
                            if (ch && slave_edit_buffer.size() < (slave_edit_token?128u:15u))
                                slave_edit_buffer.push_back(ch);
                        }
                        toast(slave_edit_token ? "TOKEN: " + slave_edit_buffer + " (ENTER SAVE)" :
                              "IP: " + slave_edit_buffer + " (ENTER SAVE)");
                        continue;
                    }
                    if (lcd_view == 4 && ie.value == 1 && ie.code == KEY_ENTER &&
                        settings_sel >= 0 && settings_sel < (int)settings.size()) {
                        const std::string name = settings[settings_sel].name;
                        if (name == "SLAVE ADDRESS" || name == "SLAVE TOKEN") {
                            slave_text_edit=true;
                            slave_edit_token=name == "SLAVE TOKEN";
                            slave_edit_buffer=slave_edit_token ? std::string() : slave_host;
                            toast(slave_edit_token ? "TOKEN: TYPE NEW TOKEN" : "IP: " + slave_edit_buffer);
                            continue;
                        }
                    }
                    if (ie.code == 1) {   // Esc: a tap is its binding, holding it quits
                        if (ie.value == 1) { esc_down = true; esc_t0 = now_ms(); }
                        else if (ie.value == 0 && esc_down) { esc_down = false; if (now_ms() - esc_t0 < ESC_SHORT_LIMIT_MS) handle_key(1, kbd.mods); }
                        continue;
                    }
                    if (ie.value == 1) handle_key(ie.code, kbd.mods);
                }
            while (script_i < script.size() && (fs - t0) / 1000.0 >= script[script_i].t) {
                const ScriptEv& se = script[script_i++];
                if (se.kind == 0) handle_key(se.code, se.mods);
                else if (se.kind == 1) { esc_down = true; esc_t0 = now_ms(); }
                else { esc_down = false; if (now_ms() - esc_t0 < ESC_SHORT_LIMIT_MS) handle_key(1, se.mods); }
            }
            // The shell handles the long-Esc indicator.
            // Long Esc is handled by Gh0st; SIGTERM triggers graceful shutdown.
        }
        beat += dt * bpm / 60.0;
        // Execute on the renderer thread using the SAME beat as the compositor.
        // Defer if a transition is active, rather than interrupting it.
        if (sync_scene >= 0 && beat >= sync_target_beat && !trans_active) {
            const int target = sync_scene;
            sync_scene = -1;
            sync_target_beat = -1.0;
            start_transition(target, trans_mode_sel, LEN_V[trans_len_i]);
        }

        // ---- finish a transition that has run its length, then handle bar edges (staged scene, mix)
        if (trans_active && (beat - trans_start) / trans_len >= 1.0) {
            apply_scene(trans_snap);
            live_scene = trans_live_idx;
            trans_active = false;
            snapshot_pending=true;
            if (trans_live_idx >= 0) printf("scene %d live\n", trans_live_idx + 1); else printf("the staged look is live\n");
        }
        // Reconcile after transition completion and significant random changes.
        // Retry only enqueueing a fresh current snapshot; never replay old takes.
        if (!trans_active && snapshot_pending && queue_live_snapshot())
            snapshot_pending=false;
        int bar_now = (int)floor(beat / 4.0);
        bool bar_edge = bar_now != last_bar;
        last_bar = bar_now;
        if (bar_edge) {
            if ((pending >= 0 || cue_custom) && pending_go && !trans_active) take_cue();
            if (mix_on && !mix.empty() && !mix_assisted) {
                mix_bars_left--;   // hold bars count from the bar an entry started on, whatever the transition does
                if (mix_bars_left <= 0 && !trans_active) {
                    mix_idx = (mix_idx + 1) % (int)mix.size();
                    const MixEntry& e = mix[mix_idx];
                    printf("mix entry %d of %zu: hold %d bars\n", mix_idx + 1, mix.size(), e.bars);
                    start_transition(e.scene, e.mode, e.beats);
                    mix_bars_left = e.bars;
                }
            }
        }
        double tp = trans_active ? (beat - trans_start) / trans_len : 0.0;

        // ---- camera: start it while a layer shows it, stop it a few seconds after the last layer lets go
        if (cam_idx >= 0) {
            bool used = false;
            for (int i = 0; i < NL; i++) {
                if (layers[i].clip == cam_idx && layers[i].opacity > 0.001f && !layer_muted[i]) used = true;
                if (trans_active && next[i].clip == cam_idx && next[i].opacity > 0.001f) used = true;
                if ((pending >= 0 || cue_custom) && cue[i].clip == cam_idx && cue[i].opacity > 0.001f) used = true;
            }
            double nt = now_ms();
            if (used) {
                cam_last_used = nt;
                if (!cam.running && (!cam.failed || nt - cam.failed_at > 5000)) { cam.start(); cam_fail_reported = false; printf("camera started\n"); }
            } else if (cam.running && nt - cam_last_used > 5000) {
                cam.stop_async();
                printf("camera stopped\n");
            }
            if (cam.failed && !cam_fail_reported) { fprintf(stderr, "camera exited; check rpicam-hello --list-cameras\n"); cam_fail_reported = true; }
            if (cam.running && cam.take_frame(cam_buf.data())) {
                if (frame % 8 == 0) thumb_from_rgb(cam_buf.data(), loops[cam_idx].thumb);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, camTex);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, W, H, GL_RGB, GL_UNSIGNED_BYTE, cam_buf.data());
            }
        }

        // ---- layers into the 320x180 target; during a transition the incoming scene renders too and the two blend
        if (splash_on) {
            double st = (fs - t0) / 1000.0;
            ui_splash(splash_px.data(), st, splash_lines, st / splash_s);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, spTex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, UW, UH, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, splash_px.data());
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glViewport(0, 0, W, H);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glViewport(0, 5, W, UH);   // the 170 splash rows sit exactly where the LCD crops the frame
            glUseProgram(pScreen);
            glUniform1f(sFlip, 1.0f);
            glUniform1i(sTex, 0);
            glUniform1f(sScan, 0.0f);
            glUniform1f(sH, (float)H);
            glUniform1f(sBright, 1.0f);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        } else {
            render_layers(layers, fbo, fs);
        }
        const bool cue_show = (pending >= 0 || cue_custom) && preview_mode != 3 && !splash_on;
        if (cue_show) render_layers(cue, cueFbo, fs);
        GLuint comp_tex = fboTex;
        if (trans_active) {
            render_layers(next, rtFbo[0], fs);
            glBindFramebuffer(GL_FRAMEBUFFER, rtFbo[1]);
            glViewport(0, 0, W, H);
            glUseProgram(pTrans);
            glUniform1f(tFlip, 0.0f);
            glUniform1i(tA, 0);
            glUniform1i(tB, 1);
            glUniform1f(tP, (float)tp);
            glUniform1f(tMode, (float)trans_mode);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, rtTex[0]);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, fboTex);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            comp_tex = rtTex[1];
        }

        // ---- global feedback echo: max(current frame, decayed + slightly zoomed previous output)
        GLuint out_tex = comp_tex;
        if (FB_V[fbi] > 0.0f) {
            if (fb_clear) {
                for (int i = 0; i < 2; i++) {
                    glBindFramebuffer(GL_FRAMEBUFFER, fbFbo[i]);
                    glClearColor(0, 0, 0, 1);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
                fb_clear = false;
            }
            int cur = fbcur, prv = 1 - fbcur;
            glBindFramebuffer(GL_FRAMEBUFFER, fbFbo[cur]);
            glViewport(0, 0, W, H);
            glUseProgram(pFb);
            glUniform1f(fFlip, 0.0f);
            glUniform1i(fCur, 0);
            glUniform1i(fPrev, 1);
            glUniform1f(fAmt, FB_V[fbi]);
            glUniform1f(fZoom, 0.985f);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, fbTex[prv]);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, comp_tex);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            out_tex = fbTex[cur];
            fbcur = prv;
        }
        double t_sub = now_ms();

        // ---- LCD: video preview (RGB565 target, read back), CPU drawn interface on top, copied to the framebuffer
        double t_gpu = 0, t_rd = 0, t_cv = 0;
        if ((lcd.ok || !dump_prefix.empty()) && frame % lcd_div == 0 && !paused) {
            double a = now_ms(), g = a, b = a;
            bool have_pv = false;
            {   // every view shows the video: full on view 1, dimmed behind the interface on 2 and 3
                if (pv565) {
                    glBindFramebuffer(GL_FRAMEBUFFER, pvFbo);
                    glViewport(0, -5, W, H);   // crop rows 5..174 of the 180
                    GLuint lcd_tex = out_tex;
                    bool pip = false;
                    if (cue_show) { int pm = preview_mode == 0 ? (headless ? 1 : 2) : preview_mode; if (pm == 2) lcd_tex = cueTex; else pip = true; }
                    draw_screen(lcd_tex, 0.0f);
                    if (pip) {   // a small picture of the staged look in the top right corner
                        glEnable(GL_SCISSOR_TEST);
                        glScissor(215, 108, 102, 58);
                        glClearColor(1.0f, 0.69f, 0.0f, 1);
                        glClear(GL_COLOR_BUFFER_BIT);
                        glDisable(GL_SCISSOR_TEST);
                        glViewport(216, 109, 100, 56);
                        draw_screen(cueTex, 0.0f);
                    }
                    glFinish();
                    g = now_ms();
                    glReadPixels(0, 0, 320, 170, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, rb16.data());
                    b = now_ms();
                    for (int y = 0; y < 170; y++) memcpy(&pv_top[(size_t)y * 320], &rb16[(size_t)(169 - y) * 320], 640);
                } else {
                    glFinish();
                    g = now_ms();
                    glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, rb.data());
                    b = now_ms();
                    rgba_to_top(rb.data(), pv_top.data());
                }
                have_pv = true;
            }
            UiState us;
            us.view = lcd_view; us.sel = sel; us.live_scene = live_scene; us.pending = pending; us.pending_go = pending_go;
            us.trans_active = trans_active; us.trans_target = trans_live_idx; us.trans_mode = trans_mode; us.trans_mode_sel = trans_mode_sel;
            us.trans_prog = trans_active ? (beat - trans_start) / trans_len : 0.0; us.trans_len_sel = LEN_V[trans_len_i];
            us.mix_on = mix_on; us.mix_idx = mix_idx; us.mix_bars_left = mix_bars_left; us.fbi = (pending >= 0 || cue_custom) ? cue_fb : fbi; us.lcd_div = lcd_div;
            us.scan = scan; us.bpm = bpm; us.beat = beat;
            us.hide = ui_hide || splash_on;
            us.cue_kind = pending >= 0 ? 1 : (cue_custom ? 2 : 0); us.cue_scene = pending; us.blackout = blackout; us.bright = master_bright; us.dim = ui_dim;
            std::vector<std::pair<std::string, std::string>> set_view;
            if (lcd_view == 4) for (auto& st : settings) set_view.push_back({ st.name, st.get() });
            us.clip_keys = &clip_keys; us.guide = &guide_lines; us.guide_page = guide_page; us.settings = &set_view; us.settings_sel = settings_sel;
            us.quit_prog = 0.0; // do not draw a competing quit indicator
            us.toast = now_ms() < action_toast_until ? action_toast : "";
            us.clip_bank = clip_bank; us.clip_banks = std::max(1, ((int)loops.size() + 9) / 10);
            for (int i = 0; i < NL; i++) us.muted[i] = layer_muted[i];
            if (live_scene >= 0) {
                bool same = scenes[live_scene].fb == fbi;
                for (int i = 0; i < NL && same; i++) same = same_params(scenes[live_scene].l[i], layers[i]);
                us.dirty = !same;
            }
            ui_draw(ui_buf.data(), have_pv ? pv_top.data() : nullptr, us, (pending >= 0 || cue_custom) ? cue : layers, loops, scenes, mix);
            if (lcd.ok) lcd_put(lcd, ui_buf.data());
            if (web.active() && ((frame % 30)==0)) web_monitor=vj_bmp(ui_buf.data(),320,170);
            if (!dump_prefix.empty() && std::find(dump_frames.begin(), dump_frames.end(), frame) != dump_frames.end()) {
                char dp[512];
                snprintf(dp, sizeof dp, "%s_%ld.raw", dump_prefix.c_str(), frame);
                if (FILE* df = fopen(dp, "wb")) { fwrite(ui_buf.data(), 2, ui_buf.size(), df); fclose(df); }
            }
            double c = now_ms();
            t_gpu = g - a; t_rd = b - g; t_cv = c - b;
        }

        // ---- HDMI: integer-scaled, letterboxed (skipped in headless mode)
        if (!headless) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, dw, dh);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glViewport((dw - W * scale) / 2, (dh - H * scale) / 2, W * scale, H * scale);
        draw_screen(out_tex, scan ? 1.0f : 0.0f);
        if (bar && !splash_on) {   // frame-time bar: 0..50 ms across the width, white tick at 33.3 ms
            int vx = (dw - W * scale) / 2, vy = (dh - H * scale) / 2, by = vy + (H - 3) * scale;
            int barw = std::min(W, (int)(prev_tot / 50.0 * W));
            glEnable(GL_SCISSOR_TEST);
            glScissor(vx, by, W * scale, 3 * scale);
            glClearColor(0.1f, 0.1f, 0.1f, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glScissor(vx, by, barw * scale, 3 * scale);
            if (prev_tot <= 34.0) glClearColor(0, 0.9f, 0, 1); else glClearColor(0.9f, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            glScissor(vx + (int)(33.3 / 50.0 * W) * scale, by, scale, 3 * scale);
            glClearColor(1, 1, 1, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            int bi = (int)floor(fmod(beat, 4.0));   // four pips bottom-left, current beat lit (beat 1 red)
            for (int k = 0; k < 4; k++) {
                glScissor(vx + (4 + k * 6) * scale, vy + 3 * scale, 4 * scale, 4 * scale);
                if (k == bi) { if (k == 0) glClearColor(1.0f, 0.25f, 0.25f, 1); else glClearColor(0.85f, 0.85f, 0.85f, 1); }
                else glClearColor(0.15f, 0.15f, 0.15f, 1);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glDisable(GL_SCISSOR_TEST);
        }

        }
        double t_sw0 = now_ms();
        if (!headless) {
            SDL_GL_SwapWindow(win);
            // SDL does not return a swap status; detailed EGL diagnostics
            // remain available with EGL_LOG_LEVEL=debug.
        } else glFinish();
        double t_end = now_ms();

        prev_tot = t_end - fs;
        win_st.add(t_sub - fs, t_gpu, t_rd, t_cv, t_end - t_sw0, prev_tot);
        all_st.add(t_sub - fs, t_gpu, t_rd, t_cv, t_end - t_sw0, prev_tot);
        frame++;
        if (t_end - win_start >= 1000.0) {
            for (GLenum ge = glGetError(); ge != GL_NO_ERROR; ge = glGetError()) fprintf(stderr, "GL error 0x%x\n", ge);
            win_st.print("", (t_end - win_start) / 1000.0);
            win_st = Stats();
            win_start = t_end;
        }
        if (bench > 0 && (t_end - t0) >= bench * 1000.0) break;
        int cap = fps_cap > 0 ? fps_cap : (headless ? 30 : 0);   // no vsync without a display, so headless paces the loop itself
        if (cap > 0) {
            double el = now_ms() - fs, target = 1000.0 / cap;
            if (el < target - 1.0) usleep((useconds_t)((target-el-1.0)*1000));
        }
    }

    slave_forward.stop();
    all_st.print("SUMMARY", (now_ms() - t0) / 1000.0);
    cam.stop();
    fbcon_unbind(false);
    tty_graphics(false);
    if (lcd.map) munmap(lcd.map, lcd.len);
    if (lcd.fd >= 0) close(lcd.fd);
    if (!headless) {
        SDL_GL_DeleteContext(ctx);
        SDL_DestroyWindow(win);
        SDL_Quit();
    } else {
        eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(egl_dpy, egl_ctx);
        eglTerminate(egl_dpy);
    }
    return 0;
}

/*
README (vjZero test10)
Build: ./build.sh
LCD only on gh0st OS: ./spike --headless
HDMI from SSH: sudo SDL_VIDEODRIVER=kmsdrm ./spike --card 0 --grab
Use ./spike --help for command-line options.
Default controls: digits stage scenes 1-10; Shift+digits stage 11-20.
Ctrl+digits save 1-10; Ctrl+Shift+digits save 11-20.
Enter takes staged cue on next bar; Shift+Enter takes immediately.
Q-P clips, Shift+Q-P next clip bank, Sym+Q-P following bank.
Tab cycles layers/gallery/scenes; Fn+H cycles key guide/settings.
Fn+Tab is reserved for gh0st OS app switching.
Z-M effects; Shift+Z-M second effects bank; Ctrl+effect key reverses.
Settings scroll with Fn up/down, adjust with Fn left/right; footer displays changes.
Camera orientation defaults to 180 degrees and can be changed in Settings.
Hold Esc to quit. Edit keymap.cfg and Ctrl+Tab reloads it.
*/
