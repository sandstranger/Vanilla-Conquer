//
// Copyright 2020 Electronic Arts Inc.
//
// TiberianDawn.DLL and RedAlert.dll and corresponding source code is free
// software: you can redistribute it and/or modify it under the terms of
// the GNU General Public License as published by the Free Software Foundation,
// either version 3 of the License, or (at your option) any later version.

// TiberianDawn.DLL and RedAlert.dll and corresponding source code is distributed
// in the hope that it will be useful, but with permitted additional restrictions
// under Section 7 of the GPL. See the GNU General Public License in LICENSE.TXT
// distributed with this program. You should have received a copy of the
// GNU General Public License along with permitted additional restrictions
// with this program. If not, see https://github.com/electronicarts/CnC_Remastered_Collection

/***************************************************************************
 **   C O N F I D E N T I A L --- W E S T W O O D   A S S O C I A T E S   **
 ***************************************************************************
 *                                                                         *
 *                 Project Name : Westwood Win32 Library                   *
 *                                                                         *
 *                    File Name : DDRAW.CPP                                *
 *                                                                         *
 *                   Programmer : Philip W. Gorrow                         *
 *                                                                         *
 *                   Start Date : October 10, 1995                         *
 *                                                                         *
 *                  Last Update : October 10, 1995   []                    *
 *                                                                         *
 *-------------------------------------------------------------------------*
 * Functions:                                                              *
 * - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - */

/*=========================================================================*/
/* The following PRIVATE functions are in this file:                       */
/*=========================================================================*/

/*= = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = = =*/

#include "gbuffer.h"
#include "palette.h"
#include "video.h"
#include "wwkeyboard.h"
#include "wwmouse.h"
#include "settings.h"
#include "debugstring.h"

#include <SDL.h>
#include "renderlayers.h"
#include "motioninterpolation.h"
#include "mapzoom.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#if ANDROID
#include <atomic>
#include <mutex>
#include <string>
#include "SwappyController.h"
using namespace std;

// (set through JNA on the java side's thread, read on the game's)
static std::mutex g_pathToSDLControllerDBMutex;
static string g_pathToSDLControllerDB;
static std::atomic<bool> g_useGLES2_0(false);
static std::atomic<bool> g_enableVsync(true);
#endif

extern WWKeyboardClass* Keyboard;
SDL_Window* window;
static SDL_Renderer* renderer;
static SDL_Palette* palette;
static Uint32 pixel_format;
static SDL_Rect render_dst;
static void Render_Map_Zoom(SDL_Texture* tex, float tex_scale_x, float tex_scale_y, const int zoom[6]);

static struct
{
    int GameW;
    int GameH;
    bool Clip;
    float ScaleX{1.0f};
    float ScaleY{1.0f};
    void* Raw;
    int W;
    int H;
    int HotX;
    int HotY;
    float X;
    float Y;
    SDL_Cursor* Pending;
    SDL_Cursor* Current;
    SDL_Surface* Surface;
    unsigned Version; // bumped by Update_HWCursor: the emulated cursor's texture is made again
} hwcursor;

#define ARRAY_SIZE(x) int(sizeof(x) / sizeof(x[0]))
#define MAKEFORMAT(f)                                                                                                  \
    {                                                                                                                  \
        SDL_PIXELFORMAT_##f, #f                                                                                        \
    }
Uint32 SettingsPixelFormat()
{
    /*
    ** Known good RGB formats for both the surface and texture.
    */
    static struct
    {
        Uint32 format;
        std::string name;
    } formats[] = {
        MAKEFORMAT(ARGB8888),
        MAKEFORMAT(RGBA8888),
        MAKEFORMAT(ABGR8888),
        MAKEFORMAT(BGRA8888),
        MAKEFORMAT(RGB24),
        MAKEFORMAT(BGR24),
        MAKEFORMAT(RGB888),
        MAKEFORMAT(BGR888),
        MAKEFORMAT(RGB555),
        MAKEFORMAT(BGR555),
        MAKEFORMAT(RGB565),
        MAKEFORMAT(BGR565),
    };

    std::string str = Settings.Video.PixelFormat;

    for (auto& c : str) {
        c = toupper(c);
    }

    for (int i = 0; i < ARRAY_SIZE(formats); i++) {
        if (str.compare(formats[i].name) == 0) {
            return formats[i].format;
        }
    }

    return SDL_PIXELFORMAT_UNKNOWN;
}

// Compose original palette-table effects against the interpolated scene at output resolution.
// SDL/Metal presents the resulting frame; simulation and saved coordinates stay untouched.
class SmoothCompositor
{
    SDL_Texture* texture = nullptr;
    int width = 0, height = 0;
public:
    ~SmoothCompositor() { Clear(); }
    void Clear() { if (texture) SDL_DestroyTexture(texture); texture=nullptr; }
    bool Render(const int* zoom = nullptr)
    {
        const auto& frame=RenderLayers::frame;
        if (!frame.ready || !Settings.Video.SmoothMotion || frame.width<=0 || frame.height<=0) return false;
        int window_w, window_h, output_w, output_h;
        SDL_GetWindowSize(window, &window_w, &window_h);
        SDL_GetRendererOutputSize(renderer, &output_w, &output_h);
        // Keep world interpolation at its previous working resolution. Native
        // sidebar art is overlaid by SDL at the full Retina output resolution.
        const int world_w = std::max(1, render_dst.w * window_w / std::max(1, output_w));
        const int world_h = std::max(1, render_dst.h * window_h / std::max(1, output_h));
        if (!texture || width!=world_w || height!=world_h) {
            Clear(); width=world_w; height=world_h;
            texture=SDL_CreateTexture(renderer,SDL_PIXELFORMAT_RGBA32,SDL_TEXTUREACCESS_STREAMING,width,height);
            if (!texture) return false;
            SDL_SetTextureScaleMode(texture,SDL_ScaleModeNearest);
        }
        uint32_t colors[256];
        for (int i=0;i<256;++i) {
            unsigned char rgba[4]={palette->colors[i].r,palette->colors[i].g,palette->colors[i].b,255};
            std::memcpy(&colors[i],rgba,4);
        }
        const auto presentation=std::chrono::steady_clock::now();
        RenderLayers::frame.presentation_time=std::chrono::duration<double>(presentation.time_since_epoch()).count();
        const double fraction=MotionInterpolation::Fraction(
            std::chrono::duration<double>(presentation-frame.tick_start).count(),frame.duration);
        const float scale_x=float(width)/frame.width, scale_y=float(height)/frame.height;
        const auto& pixels=RenderLayers::Compose(width,height,colors,fraction);
        if (SDL_UpdateTexture(texture,nullptr,pixels.data(),width*4)!=0) return false;
        SDL_RenderCopy(renderer,texture,nullptr,&render_dst);
        if (zoom) Render_Map_Zoom(texture, scale_x, scale_y, zoom);
        // Opt-in, bounded diagnostic trace of actual presentation calls, never simulation inputs.
        static FILE* trace = nullptr;
        static bool trace_checked = false;
        static int trace_frames = 0;
        static bool trace_started = false;
        if (!trace_checked) {
            trace_checked = true;
            const char* path = std::getenv("VANILLA_MOTION_TRACE");
            if (path && *path) {
                trace = std::fopen(path, "w");
                if (trace) std::fprintf(trace, "time_us,logical_tick,fraction,object,x,y,scale_x,scale_y,simulation_pending,raster_hash\n");
            }
        }
        if (trace && trace_frames < 1800) {
            for (size_t i = 0; i < frame.layers.size(); ++i) {
                const auto& layer = frame.layers[i];
                if (!layer.selected || !layer.object) continue;
                if (!trace_started) {
                    const auto& history=layer.timeline;
                    if (history.size()<2 || (history.back().x==history[history.size()-2].x &&
                                             history.back().y==history[history.size()-2].y)) continue;
                    trace_started=true;
                }
                double dx,dy; RenderLayers::Offset(layer,fraction,dx,dy);
                uint64_t raster_hash=1469598103934665603ULL;
                const int left=std::max(0,int((layer.x-8)*scale_x));
                const int top=std::max(0,int((layer.y-8)*scale_y));
                const int right=std::min(width,int((layer.x+layer.width+8)*scale_x));
                const int bottom=std::min(height,int((layer.y+layer.height+8)*scale_y));
                for (int y=top;y<bottom;++y) for(int x=left;x<right;++x)
                    raster_hash=(raster_hash^pixels[y*width+x])*1099511628211ULL;
                auto time = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                std::fprintf(trace, "%lld,%lu,%.6f,%u,%.6f,%.6f,%.3f,%.3f,%d,%llu\n", (long long)time,
                             frame.logical_tick, fraction, layer.object, (layer.anchor_x+dx)*scale_x, (layer.anchor_y+dy)*scale_y,
                             scale_x, scale_y, int(frame.simulation_pending),static_cast<unsigned long long>(raster_hash));
                std::fflush(trace);
                if (++trace_frames == 1800) { std::fclose(trace); trace = nullptr; }
                break;
            }
        }
        return true;
    }
};
static SmoothCompositor smooth_compositor;

// The smooth motion's frames composed by the GPU. SmoothCompositor builds every frame shown on the CPU at the output's
// resolution (the tick's background scaled up, each object's layer at its interpolated position, palette-table effects
// against what is under it) and uploads it whole: some 10 MB a frame at 2400x1080, on the game's thread. Here, once a
// tick (RenderLayers::frame.serial) or palette change, the background (at the game's resolution) and all the layers
// packed into one atlas are uploaded, into one of three sets of textures in turn (never one a frame in flight still
// reads); every frame shown then only draws quads. Its differences from the CPU's: a layer at a fractional position
// keeps hard pixel edges (the CPU blends its edge pixels bilinearly), and an effect table (a shadow, a translucency: each
// palette colour remapped) is fitted per channel as dst * a + b, drawn as a multiply and an add or subtract. The game
// makes its tables as fades and blends towards a colour, which this fits; the CPU's result is also snapped to the
// palette. VANILLA_MOTION_TRACE (its raster hashes) and VANILLA_SMOOTH_CPU keep the CPU's.
class GpuCompositor
{
    enum { COLOUR, MULTIPLY, ADD, SUBTRACT, ATLASES };
    struct Set
    {
        SDL_Texture* background = nullptr;
        int bw = 0, bh = 0;
        SDL_Texture* atlas[ATLASES] = {};
        int aw[ATLASES] = {}, ah[ATLASES] = {};
    };
    struct Place
    {
        int x, y;
        bool effects, add, sub;
    };
    struct Fit
    {
        uint32_t multiply, add, sub; // RGBA bytes
        bool hasAdd, hasSub;
    };
    Set sets[3];
    int current = -1;
    bool built = false;
    unsigned long serial = 0;
    uint32_t colors[256] = {};
    std::vector<Place> places;
    std::vector<Fit> fits;
    std::vector<uint32_t> buffers[ATLASES];
    bool used[ATLASES] = {};
    int atlasW = 0, atlasH = 0;
    std::vector<SDL_Vertex> verts;
    std::vector<int> indices;
    SDL_Texture* batchTexture = nullptr;
    SDL_BlendMode batchBlend = SDL_BLENDMODE_NONE;
    SDL_BlendMode subMode = SDL_BLENDMODE_INVALID;
    bool subChecked = false, subOk = false;
    // SDL_RenderGeometry refuses texture coordinates outside [0, 1] (SDL2's own; SDL3, under sdl2-compat on Android,
    // takes them): the background's half output pixel to the left/top is clamped then
    bool uvStrict = false, uvChecked = false;

    static SDL_Texture* Texture(SDL_Texture* texture, int& w0, int& h0, int w, int h)
    {
        if (texture && w0 >= w && h0 >= h) {
            return texture;
        }
        if (texture) {
            SDL_DestroyTexture(texture);
        }
        w0 = std::max(w, w0);
        h0 = std::max(h, h0);
        texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, w0, h0);
        if (texture) {
            SDL_SetTextureScaleMode(texture, SDL_ScaleModeNearest);
        } else {
            w0 = h0 = 0;
        }
        return texture;
    }

    static uint32_t Rgba(int r, int g, int b)
    {
        unsigned char p[4] = {(unsigned char)r, (unsigned char)g, (unsigned char)b, 255};
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    }
    static int Channel(uint32_t color, int channel)
    {
        return reinterpret_cast<const unsigned char*>(&color)[channel];
    }

    // dst * a + b per channel, a in [0, 1], least squares over the palette's colours and where the table sends them
    Fit Fit_Table(const std::array<unsigned char, 256>& table)
    {
        int mul[3], add[3], sub[3];
        for (int c = 0; c < 3; ++c) {
            double sx = 0, sy = 0, sxx = 0, sxy = 0;
            for (int i = 0; i < 256; ++i) {
                const double x = Channel(colors[i], c), y = Channel(colors[table[i]], c);
                sx += x; sy += y; sxx += x * x; sxy += x * y;
            }
            const double n = 256.0, var = sxx - sx * sx / n;
            double a = var > 1e-9 ? (sxy - sx * sy / n) / var : 1.0;
            a = std::max(0.0, std::min(1.0, a));
            const double b = (sy - a * sx) / n;
            mul[c] = int(std::lround(a * 255.0));
            add[c] = b > 0 ? int(std::lround(std::min(255.0, b))) : 0;
            sub[c] = b < 0 ? int(std::lround(std::min(255.0, -b))) : 0;
        }
        Fit fit;
        fit.multiply = Rgba(mul[0], mul[1], mul[2]);
        fit.add = Rgba(add[0], add[1], add[2]);
        fit.sub = Rgba(sub[0], sub[1], sub[2]);
        fit.hasAdd = add[0] | add[1] | add[2];
        fit.hasSub = sub[0] | sub[1] | sub[2];
        return fit;
    }

    bool Build()
    {
        const auto& frame = RenderLayers::frame;
        if (!subChecked) {
            subChecked = true;
            subMode = SDL_ComposeCustomBlendMode(SDL_BLENDFACTOR_ONE, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_REV_SUBTRACT,
                                                 SDL_BLENDFACTOR_ZERO, SDL_BLENDFACTOR_ONE, SDL_BLENDOPERATION_ADD);
            SDL_BlendMode old;
            SDL_GetRenderDrawBlendMode(renderer, &old);
            subOk = SDL_SetRenderDrawBlendMode(renderer, subMode) == 0;
            SDL_SetRenderDrawBlendMode(renderer, old);
        }
        fits.clear();
        for (const auto& table : frame.effects) {
            fits.push_back(Fit_Table(table));
        }

        // the layers' places in the atlas: rows, the tallest first, 1 pixel of nothing between them
        const size_t count = frame.layers.size();
        std::vector<int> order(count);
        int widest = 1;
        for (size_t i = 0; i < count; ++i) {
            order[i] = int(i);
            widest = std::max(widest, frame.layers[i].width);
        }
        std::sort(order.begin(), order.end(), [&](int a, int b) { return frame.layers[a].height > frame.layers[b].height; });
        places.assign(count, Place{0, 0, false, false, false});
        atlasW = std::max(1024, widest + 2);
        int x = 1, y = 1, row = 0;
        for (int i : order) {
            const auto& layer = frame.layers[i];
            if (x + layer.width + 1 > atlasW) {
                x = 1;
                y += row + 1;
                row = 0;
            }
            places[i].x = x;
            places[i].y = y;
            x += layer.width + 1;
            row = std::max(row, layer.height);
        }
        atlasH = y + row + 1;

        const uint32_t white = Rgba(255, 255, 255), black = Rgba(0, 0, 0);
        const size_t size = size_t(atlasW) * atlasH;
        buffers[COLOUR].assign(size, 0);
        for (int a = MULTIPLY; a < ATLASES; ++a) {
            used[a] = false;
        }
        bool effects = false;
        for (size_t i = 0; i < count && !effects; ++i) {
            for (unsigned short e : frame.layers[i].effects) {
                if (e) {
                    effects = true;
                    break;
                }
            }
        }
        if (effects) {
            buffers[MULTIPLY].assign(size, white);
            buffers[ADD].assign(size, black);
            buffers[SUBTRACT].assign(size, black);
        }
        for (size_t i = 0; i < count; ++i) {
            const auto& layer = frame.layers[i];
            Place& place = places[i];
            for (int ly = 0; ly < layer.height; ++ly) {
                const size_t row0 = size_t(place.y + ly) * atlasW + place.x;
                for (int lx = 0; lx < layer.width; ++lx) {
                    const int n = ly * layer.width + lx;
                    if (!layer.mask[n]) {
                        continue;
                    }
                    const unsigned short effect = layer.effects[n];
                    if (!effect) {
                        buffers[COLOUR][row0 + lx] = colors[layer.pixels[n]];
                        continue;
                    }
                    if (effect > fits.size()) {
                        continue;
                    }
                    const Fit& fit = fits[effect - 1];
                    place.effects = true;
                    used[MULTIPLY] = true;
                    buffers[MULTIPLY][row0 + lx] = fit.multiply;
                    if (fit.hasAdd) {
                        place.add = used[ADD] = true;
                        buffers[ADD][row0 + lx] = fit.add;
                    }
                    if (fit.hasSub && subOk) {
                        place.sub = used[SUBTRACT] = true;
                        buffers[SUBTRACT][row0 + lx] = fit.sub;
                    }
                }
            }
        }

        // into the next set of textures
        current = (current + 1) % 3;
        Set& set = sets[current];
        std::vector<uint32_t> background(size_t(frame.width) * frame.height);
        for (size_t i = 0; i < background.size(); ++i) {
            background[i] = colors[frame.background[i]];
        }
        set.background = Texture(set.background, set.bw, set.bh, frame.width, frame.height);
        if (!set.background) {
            return false;
        }
        SDL_Rect rect = {0, 0, frame.width, frame.height};
        SDL_UpdateTexture(set.background, &rect, background.data(), frame.width * 4);
        if (!uvChecked) {
            // texture coordinates outside [0, 1] taken? (an invisible triangle: alpha 0, blended)
            uvChecked = true;
            SDL_Vertex t[3];
            std::memset(t, 0, sizeof(t));
            t[1].position.x = 1.0f;
            t[2].position.y = 1.0f;
            t[0].tex_coord.x = -1.0f;
            t[1].tex_coord.x = 2.0f;
            t[2].tex_coord.y = 2.0f;
            SDL_SetTextureBlendMode(set.background, SDL_BLENDMODE_BLEND);
            uvStrict = SDL_RenderGeometry(renderer, set.background, t, 3, nullptr, 0) != 0;
        }
        for (int a = COLOUR; a < ATLASES; ++a) {
            if (a != COLOUR && !used[a]) {
                continue;
            }
            set.atlas[a] = Texture(set.atlas[a], set.aw[a], set.ah[a], atlasW, atlasH);
            if (!set.atlas[a]) {
                return false;
            }
            SDL_Rect atlasRect = {0, 0, atlasW, atlasH};
            SDL_UpdateTexture(set.atlas[a], &atlasRect, buffers[a].data(), atlasW * 4);
        }
        return true;
    }

    void Flush()
    {
        if (!verts.empty()) {
            const int quads = int(verts.size() / 4);
            if (int(indices.size()) < quads * 6) {
                const int had = int(indices.size()) / 6;
                indices.resize(size_t(quads) * 6);
                for (int q = had; q < quads; ++q) {
                    int* ix = &indices[size_t(q) * 6];
                    ix[0] = q * 4; ix[1] = q * 4 + 1; ix[2] = q * 4 + 2;
                    ix[3] = q * 4 + 2; ix[4] = q * 4 + 1; ix[5] = q * 4 + 3;
                }
            }
            SDL_SetTextureBlendMode(batchTexture, batchBlend);
            SDL_RenderGeometry(renderer, batchTexture, verts.data(), int(verts.size()), indices.data(), quads * 6);
            verts.clear();
        }
        batchTexture = nullptr;
    }

    // A quad: screen (x0, y0)-(x1, y1), texture coordinates (u0, v0)-(u1, v1); quads in a row with one texture and blend
    // mode are one draw
    void Quad(SDL_Texture* texture, SDL_BlendMode blend, float x0, float y0, float x1, float y1, float u0, float v0,
              float u1, float v1)
    {
        if (texture != batchTexture || blend != batchBlend) {
            Flush();
            batchTexture = texture;
            batchBlend = blend;
        }
        const SDL_Color white = {255, 255, 255, 255};
        const float xs[4] = {x0, x1, x0, x1}, ys[4] = {y0, y0, y1, y1}, us[4] = {u0, u1, u0, u1}, vs[4] = {v0, v0, v1, v1};
        for (int i = 0; i < 4; ++i) {
            SDL_Vertex v;
            v.position.x = xs[i];
            v.position.y = ys[i];
            v.color = white;
            v.tex_coord.x = us[i];
            v.tex_coord.y = vs[i];
            verts.push_back(v);
        }
    }

    // The scene, game coordinate g on the screen at origin + g * scale, within 'area'
    void Scene(float ox, float oy, float scx, float scy, const SDL_Rect& area, double fraction)
    {
        const auto& frame = RenderLayers::frame;
        const Set& set = sets[current];

        // the background as the CPU's: screen pixel x shows texel floor((x - origin) / scale), not its centre's
        SDL_RenderSetClipRect(renderer, &area);
        const float e = 1.0f / 1024.0f;
        float u0 = (-0.5f / scx + e) / set.bw, v0 = (-0.5f / scy + e) / set.bh;
        if (uvStrict) {
            u0 = std::max(0.0f, u0);
            v0 = std::max(0.0f, v0);
        }
        const float u1 = (frame.width - 0.5f / scx + e) / set.bw, v1 = (frame.height - 0.5f / scy + e) / set.bh;
        Quad(set.background, SDL_BLENDMODE_NONE, ox, oy, ox + frame.width * scx, oy + frame.height * scy, u0, v0, u1, v1);
        Flush();

        // the layers, within the tactical area
        SDL_Rect clip = {int(std::ceil(ox + frame.clip_x * scx)), int(std::ceil(oy + frame.clip_y * scy)), 0, 0};
        clip.w = int(ox + (frame.clip_x + frame.clip_w) * scx) - clip.x;
        clip.h = int(oy + (frame.clip_y + frame.clip_h) * scy) - clip.y;
        if (!SDL_IntersectRect(&clip, &area, &clip)) {
            return;
        }
        SDL_RenderSetClipRect(renderer, &clip);
        for (size_t i = 0; i < frame.layers.size(); ++i) {
            const auto& layer = frame.layers[i];
            const Place& place = places[i];
            double dx, dy;
            RenderLayers::Offset(layer, fraction, dx, dy);
            const float x0 = ox + float(layer.x + dx) * scx, y0 = oy + float(layer.y + dy) * scy;
            const float x1 = x0 + layer.width * scx, y1 = y0 + layer.height * scy;
            // (each atlas's texture may be bigger than this tick's atlas: its own size)
            auto pass = [&](int a, SDL_BlendMode blend) {
                const float w = float(set.aw[a]), h = float(set.ah[a]);
                Quad(set.atlas[a], blend, x0, y0, x1, y1, place.x / w, place.y / h, (place.x + layer.width) / w,
                     (place.y + layer.height) / h);
            };
            pass(COLOUR, SDL_BLENDMODE_BLEND);
            if (place.effects) {
                pass(MULTIPLY, SDL_BLENDMODE_MOD);
                if (place.add) {
                    pass(ADD, SDL_BLENDMODE_ADD);
                }
                if (place.sub) {
                    pass(SUBTRACT, subMode);
                }
            }
        }
        Flush();
    }

public:
    ~GpuCompositor()
    {
        Clear();
    }
    void Clear()
    {
        for (auto& set : sets) {
            if (set.background) {
                SDL_DestroyTexture(set.background);
            }
            for (auto& atlas : set.atlas) {
                if (atlas) {
                    SDL_DestroyTexture(atlas);
                }
            }
            set = Set();
        }
        built = false;
        current = -1;
        subChecked = uvChecked = false;
    }

    static bool Wanted()
    {
        static const bool cpu = std::getenv("VANILLA_SMOOTH_CPU") || (std::getenv("VANILLA_MOTION_TRACE") &&
                                                                       *std::getenv("VANILLA_MOTION_TRACE"));
        return !cpu;
    }

    bool Render(const int* zoom = nullptr)
    {
        const auto& frame = RenderLayers::frame;
        if (!frame.ready || !Settings.Video.SmoothMotion || frame.width <= 0 || frame.height <= 0 ||
            frame.background.size() < size_t(frame.width) * frame.height) {
            return false;
        }
        uint32_t now[256];
        for (int i = 0; i < 256; ++i) {
            now[i] = Rgba(palette->colors[i].r, palette->colors[i].g, palette->colors[i].b);
        }
        if (!built || serial != frame.serial || std::memcmp(now, colors, sizeof(colors)) != 0) {
            std::memcpy(colors, now, sizeof(colors));
            built = Build();
            serial = frame.serial;
            if (!built) {
                return false;
            }
        }
        const auto presentation = std::chrono::steady_clock::now();
        RenderLayers::frame.presentation_time =
            std::chrono::duration<double>(presentation.time_since_epoch()).count();
        const double fraction = MotionInterpolation::Fraction(
            std::chrono::duration<double>(presentation - frame.tick_start).count(), frame.duration);

        SDL_Rect old;
        const SDL_bool clipped = SDL_RenderIsClipEnabled(renderer);
        if (clipped) {
            SDL_RenderGetClipRect(renderer, &old);
        }
        const float sx = float(render_dst.w) / frame.width, sy = float(render_dst.h) / frame.height;
        Scene(float(render_dst.x), float(render_dst.y), sx, sy, render_dst, fraction);
        if (zoom) {
            // the map zoom (Render_Map_Zoom): game area zoom[0..1] + zoom[4..5] magnified to zoom[2..3]
            const float kx = float(zoom[2]) / zoom[4], ky = float(zoom[3]) / zoom[5];
            const SDL_Rect area = {int(render_dst.x + zoom[0] * sx), int(render_dst.y + zoom[1] * sy),
                                   int(zoom[2] * sx), int(zoom[3] * sy)};
            Scene(render_dst.x + zoom[0] * sx * (1.0f - kx), render_dst.y + zoom[1] * sy * (1.0f - ky), sx * kx, sy * ky,
                  area, fraction);
        }
        SDL_RenderSetClipRect(renderer, clipped ? &old : nullptr);
        return true;
    }
};
static GpuCompositor gpu_compositor;

// The frame's texture when the smooth motion's composition is not drawn: the 8 bit surface converted and uploaded only
// when it or the palette changed (it was every frame shown), into one of three textures in turn (never one a frame in
// flight still reads, which a tile GPU's driver copies or waits for)
class PlainFrame
{
    SDL_Texture* textures[3] = {};
    int w = 0, h = 0, current = -1;
    uint64_t hash = 0;

public:
    ~PlainFrame()
    {
        Clear();
    }
    void Clear()
    {
        for (auto& texture : textures) {
            if (texture) {
                SDL_DestroyTexture(texture);
            }
            texture = nullptr;
        }
        current = -1;
    }
    SDL_Texture* Get(SDL_Surface* surface, SDL_Surface* windowSurface)
    {
        // FNV-1a over the pixels (8 bytes a step) and the palette
        uint64_t h64 = 1469598103934665603ULL;
        for (int y = 0; y < surface->h; ++y) {
            const unsigned char* row = static_cast<const unsigned char*>(surface->pixels) + size_t(y) * surface->pitch;
            int x = 0;
            for (; x + 8 <= surface->w; x += 8) {
                uint64_t v;
                std::memcpy(&v, row + x, 8);
                h64 = (h64 ^ v) * 1099511628211ULL;
            }
            for (; x < surface->w; ++x) {
                h64 = (h64 ^ row[x]) * 1099511628211ULL;
            }
        }
        for (int i = 0; i < 256; ++i) {
            const SDL_Color& c = palette->colors[i];
            h64 = (h64 ^ (uint64_t(c.r) | uint64_t(c.g) << 8 | uint64_t(c.b) << 16)) * 1099511628211ULL;
        }
        if (current >= 0 && h64 == hash && w == surface->w && h == surface->h) {
            return textures[current];
        }
        if (w != surface->w || h != surface->h) {
            Clear();
            w = surface->w;
            h = surface->h;
        }
        current = (current + 1) % 3;
        if (!textures[current]) {
            textures[current] =
                SDL_CreateTexture(renderer, windowSurface->format->format, SDL_TEXTUREACCESS_STREAMING, w, h);
        }
        SDL_BlitSurface(surface, NULL, windowSurface, NULL);
        SDL_UpdateTexture(textures[current], NULL, windowSurface->pixels, windowSurface->pitch);
        hash = h64;
        return textures[current];
    }
};
static PlainFrame plain_frame;

// The frame shown. Android: every frame through Swappy, the app's frame pacing: SDL_RenderPresent is the renderer's
// commands sent to GL (SDL_RenderFlush) and then SDL_GL_SwapWindow, a plain eglSwapBuffers; Swappy's swap takes its
// place (SDL's when Swappy does not swap: a capture tool, no surface)
static void Present()
{
#ifdef ANDROID
    SDL_RenderFlush(renderer);
    if (SwappySwapBuffers()) {
        return;
    }
#endif
    SDL_RenderPresent(renderer);
}

static void Update_HWCursor();

#if ANDROID
extern "C" {
__attribute__((used)) __attribute__((visibility("default")))
void setUseGLES2_0State(const int useGLES2_0) {   // (an int: JNA passes a java 'boolean' as a 32 bit int)
    g_useGLES2_0 = useGLES2_0 != 0;
}
__attribute__((used)) __attribute__((visibility("default")))
void setPathToSDLControllerDB (const char *pathToSDLControllerDB){
    std::lock_guard<std::mutex> lock(g_pathToSDLControllerDBMutex);
    g_pathToSDLControllerDB = pathToSDLControllerDB != nullptr ? pathToSDLControllerDB : ""; // (a string of null is undefined)
}
__attribute__((used)) __attribute__((visibility("default")))
void setEnableVsyncState (const int enableVsync){   // (an int: JNA passes a java 'boolean' as a 32 bit int)
    g_enableVsync = enableVsync != 0;
}
}
#endif

#ifndef ANDROID
static void Update_HWCursor_Settings()
#else
void Update_HWCursor_Settings()
#endif
{
    /*
    ** Update mouse scaling settings.
    */
    int win_w, win_h;
    SDL_GetRendererOutputSize(renderer, &win_w, &win_h);
    int mouse_w, mouse_h;
    SDL_GetWindowSize(window, &mouse_w, &mouse_h);
    // SDL mouse coordinates and native cursor sizes use window points, not Retina pixels.
    hwcursor.ScaleX = mouse_w / (float)hwcursor.GameW;
    hwcursor.ScaleY = mouse_h / (float)hwcursor.GameH;

    /*
    ** Update screen boxing settings.
    */
    float ar = (float)hwcursor.GameW / hwcursor.GameH;
    if (Settings.Video.Boxing) {
        size_t colonPos = Settings.Video.BoxingAspectRatio.find(":");
        std::string arW;
        std::string arH;

        /*
        ** If we don't have a valid string for aspect ratio, default back to 4:3.
        */
        if (colonPos == std::string::npos) {
            arW = "4";
            arH = "3";
        } else {
            size_t arLen = Settings.Video.BoxingAspectRatio.length();
            arW = Settings.Video.BoxingAspectRatio.substr(0, colonPos);
            arH = Settings.Video.BoxingAspectRatio.substr(colonPos + 1, arLen - colonPos);
        }

        ar = std::stof(arW) / std::stof(arH);

        render_dst.w = win_w;
        render_dst.h = render_dst.w / ar;
        if (render_dst.h > win_h) {
            render_dst.h = win_h;
            render_dst.w = render_dst.h * ar;
        }
        render_dst.x = (win_w - render_dst.w) / 2;
        render_dst.y = (win_h - render_dst.h) / 2;
    } else {
        render_dst.w = win_w;
        render_dst.h = win_h;
        render_dst.x = 0;
        render_dst.y = 0;
    }

    /*
    ** Ensure cursor clip is in the desired state.
    */
    Set_Video_Cursor_Clip(hwcursor.Clip);

    /*
    ** Update visible cursor scaling.
    */
    Update_HWCursor();
}

class SurfaceMonitorClassDummy : public SurfaceMonitorClass
{

public:
    SurfaceMonitorClassDummy()
    {
    }

    virtual void Restore_Surfaces()
    {
    }

    virtual void Set_Surface_Focus(bool in_focus)
    {
    }

    virtual void Release()
    {
    }
};

SurfaceMonitorClassDummy AllSurfacesDummy;           // List of all direct draw surfaces
SurfaceMonitorClass& AllSurfaces = AllSurfacesDummy; // List of all direct draw surfaces

/***********************************************************************************************
 * Set_Video_Mode -- Initializes Direct Draw and sets the required Video Mode                  *
 *                                                                                             *
 * INPUT:           int width           - the width of the video mode in pixels                *
 *                  int height          - the height of the video mode in pixels               *
 *                  int bits_per_pixel  - the number of bits per pixel the video mode supports *
 *                                                                                             *
 * OUTPUT:     none                                                                            *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *   09/26/1995 PWG : Created.                                                                 *
 *=============================================================================================*/

#ifdef ANDROID
extern int SDLCALL EventFilter(void*, SDL_Event* event);
#endif

bool Set_Video_Mode(int w, int h, int bits_per_pixel)
{
    SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS);
#ifdef ANDROID
    SDL_AddEventWatch(EventFilter, nullptr);
#endif
    SDL_ShowCursor(SDL_DISABLE);

    int win_w = w;
    int win_h = h;
    int win_flags = SDL_WINDOW_ALLOW_HIGHDPI;
    Uint32 requested_pixel_format = SettingsPixelFormat();
#ifndef ANDROID
    if (!Settings.Video.Windowed) {
        /*
        ** Native fullscreen if no proper width and height set.
        */
        if (Settings.Video.Width < w || Settings.Video.Height < h) {
            win_w = Settings.Video.Width = 0;
            win_h = Settings.Video.Height = 0;
            win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        } else {
            win_w = Settings.Video.Width;
            win_h = Settings.Video.Height;
            win_flags |= SDL_WINDOW_FULLSCREEN;
        }
    } else if (Settings.Video.WindowWidth > w || Settings.Video.WindowHeight > h) {
        win_w = Settings.Video.WindowWidth;
        win_h = Settings.Video.WindowHeight;
    } else {
        Settings.Video.WindowWidth = win_w;
        Settings.Video.WindowHeight = win_h;
    }

    window =
        SDL_CreateWindow("Vanilla Conquer", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, win_w, win_h, win_flags);
#else
    win_w = Settings.Video.Width = 0;
    win_h = Settings.Video.Height = 0;
    win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_OPENGL;
    // A window without depth and stencil buffers: SDL_Renderer draws with neither, and a tile GPU writes them out to
    // memory every frame its work is flushed before the swap (Swappy's fence does). Android picks the window's EGL
    // config when it makes the window.
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    window = SDL_CreateWindow("Vanilla Conquer", 0, 0, 0, 0, win_flags);
#endif
    if (window == nullptr) {
        DBG_ERROR("SDL_CreateWindow failed: %s", SDL_GetError());
        Reset_Video_Mode();
        return false;
    }

    DBG_INFO("Created SDL2 %s window in %dx%d", (win_flags ? "fullscreen" : "windowed"), win_w, win_h);

    pixel_format = SDL_GetWindowPixelFormat(window);
    if (pixel_format == SDL_PIXELFORMAT_UNKNOWN || SDL_BITSPERPIXEL(pixel_format) < 16) {
        DBG_ERROR("SDL2 window pixel format unsupported: %s (%d bpp)",
                  SDL_GetPixelFormatName(pixel_format),
                  SDL_BITSPERPIXEL(pixel_format));
        Reset_Video_Mode();
        return false;
    }

    DBG_INFO("  pixel format: %s (%d bpp)", SDL_GetPixelFormatName(pixel_format), SDL_BITSPERPIXEL(pixel_format));

    DBG_INFO("SDL2 drivers available: (user preference '%s')", Settings.Video.Driver.c_str());
    int renderer_index = -1;
    for (int i = 0; i < SDL_GetNumRenderDrivers(); i++) {
        SDL_RendererInfo info;
        if (SDL_GetRenderDriverInfo(i, &info) == 0) {
            if (Settings.Video.Driver.compare(info.name) == 0) {
                renderer_index = i;
            }

            DBG_INFO(" %s%s", info.name, (i == renderer_index ? " (selected)" : ""));
        }
    }

#ifndef ANDROID
    renderer = SDL_CreateRenderer(window, renderer_index, SDL_RENDERER_TARGETTEXTURE);
#else
    // (the swap interval stays 1 whatever the launcher's vsync switch: the app's frame pacing, Swappy, sets the rate)
    int renderFlags = SDL_RENDERER_TARGETTEXTURE | SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC;

    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
    // SDL_Renderer's command batching. SDL2 turns it off once a render driver is named, and sdl2-compat follows: it
    // flushed after every draw, each a draw call of its own with its vertices uploaded into one of 8 rotating buffers,
    // which the frame's render pass still reads on a tile GPU. The game makes no GL calls of its own.
    SDL_SetHint(SDL_HINT_RENDER_BATCHING, "1");
    renderer = SDL_CreateRenderer(window, renderer_index,renderFlags);
#endif
    // Interpolated positions need display-paced presentation as well as extra
    // frames. Otherwise the timer limiter drifts against the display refresh.
    if (!renderer && Settings.Video.SmoothMotion) {
        DBG_INFO("VSync renderer unavailable, using timer pacing: %s", SDL_GetError());
        renderer = SDL_CreateRenderer(window, renderer_index, SDL_RENDERER_TARGETTEXTURE);
    }
    if (renderer == nullptr) {
        DBG_ERROR("SDL_CreateRenderer failed: %s", SDL_GetError());
        Reset_Video_Mode();
        return false;
    }

    SDL_RendererInfo info;
    if (SDL_GetRendererInfo(renderer, &info) != 0) {
        DBG_ERROR("SDL_GetRendererInfo failed: %s", SDL_GetError());
        Reset_Video_Mode();
        return false;
    }

    DBG_INFO("Initialized SDL2 driver '%s'", info.name);
    DBG_INFO("  flags:");
    if (info.flags & SDL_RENDERER_SOFTWARE) {
        DBG_INFO("    SDL_RENDERER_SOFTWARE");
    }
    if (info.flags & SDL_RENDERER_ACCELERATED) {
        DBG_INFO("    SDL_RENDERER_ACCELERATED");
    }
    if (info.flags & SDL_RENDERER_PRESENTVSYNC) {
        DBG_INFO("    SDL_RENDERER_PRESENT_VSYNC");
    }
    if (info.flags & SDL_RENDERER_TARGETTEXTURE) {
        DBG_INFO("    SDL_RENDERER_TARGETTEXTURE");
    }

    DBG_INFO("  max texture size: %dx%d", info.max_texture_width, info.max_texture_height);

    DBG_INFO("  %d texture formats supported: (user preference '%s')",
             info.num_texture_formats,
             SDL_GetPixelFormatName(requested_pixel_format));

    /*
    ** Pick the first pixel format or the user requested one. It better be RGB.
    */
    pixel_format = SDL_PIXELFORMAT_UNKNOWN;
    for (int i = 0; i < info.num_texture_formats; i++) {
        if ((pixel_format == SDL_PIXELFORMAT_UNKNOWN && i == 0) || info.texture_formats[i] == requested_pixel_format) {
            pixel_format = info.texture_formats[i];
        }
    }

    for (int i = 0; i < info.num_texture_formats; i++) {
        DBG_INFO("    %s%s",
                 SDL_GetPixelFormatName(info.texture_formats[i]),
                 (pixel_format == info.texture_formats[i] ? " (selected)" : ""));
    }

    /*
    ** Set requested scaling algorithm.
    */
    if (!SDL_SetHintWithPriority(SDL_HINT_RENDER_SCALE_QUALITY, Settings.Video.Scaler.c_str(), SDL_HINT_OVERRIDE)) {
        DBG_WARN("  scaler '%s' is unsupported");
    } else {
        DBG_INFO("  scaler set to '%s'", Settings.Video.Scaler.c_str());
    }

    if (palette == nullptr) {
        palette = SDL_AllocPalette(256);
    }

    /*
    ** Set mouse scaling options.
    */
    hwcursor.GameW = w;
    hwcursor.GameH = h;
    hwcursor.X = w / 2;
    hwcursor.Y = h / 2;
    Update_HWCursor_Settings();

#ifdef ANDROID
    SDL_SetHint(SDL_HINT_TV_REMOTE_AS_JOYSTICK, "0");
    SDL_SetHint(SDL_HINT_ACCELEROMETER_AS_JOYSTICK, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT_CORRELATE_XINPUT, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS3, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAMDECK, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_WII, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_COMBINE_JOY_CONS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_SWITCH, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_JOY_CONS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_GAMECUBE, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
#endif

    /*
    ** Init gamepad.
    */
    if (Settings.Mouse.ControllerEnabled) {
#ifdef ANDROID
        SDL_Init(SDL_INIT_JOYSTICK | SDL_INIT_GAMECONTROLLER);
        string pathToSdl2ControllerDbCopy;
        {
            std::lock_guard<std::mutex> lock(g_pathToSDLControllerDBMutex);
            pathToSdl2ControllerDbCopy = g_pathToSDLControllerDB;
        }
        const auto pathToSdl2ControllerDb = pathToSdl2ControllerDbCopy.c_str();
        if (SDL_GameControllerAddMappingsFromFile(pathToSdl2ControllerDb) < 0) {
            SDL_Log("Couldn't load mappings: %s\n", SDL_GetError());
        } else{
            SDL_Log("Custom controller db was loaded from: %s", pathToSdl2ControllerDb);
        }
#else
        SDL_Init(SDL_INIT_GAMECONTROLLER);
#endif
        Keyboard->Open_Controller();
    }

    return true;
}

void Toggle_Video_Fullscreen()
{
#ifndef ANDROID
    Settings.Video.Windowed = !Settings.Video.Windowed;

    if (!Settings.Video.Windowed) {
        if (Settings.Video.Width == 0 || Settings.Video.Height == 0) {
            SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN_DESKTOP);
        } else {
            SDL_SetWindowSize(window, Settings.Video.Width, Settings.Video.Height);
            SDL_SetWindowFullscreen(window, SDL_WINDOW_FULLSCREEN);
        }
    } else {
        SDL_SetWindowFullscreen(window, 0);
        SDL_SetWindowSize(window, Settings.Video.WindowWidth, Settings.Video.WindowHeight);
    }

    Update_HWCursor_Settings();
#endif
}

void Get_Video_Scale(float& x, float& y)
{
    x = hwcursor.ScaleX;
    y = hwcursor.ScaleY;
}

void Set_Video_Cursor_Clip(bool clipped)
{
    hwcursor.Clip = clipped;

    if (window) {
        int relative;
#ifndef ANDROID
        if (Settings.Video.Windowed) {
            SDL_SetWindowGrab(window, hwcursor.Clip ? SDL_TRUE : SDL_FALSE);
            relative = SDL_SetRelativeMouseMode(
                Settings.Mouse.ControllerEnabled || (Settings.Mouse.RawInput && hwcursor.Clip) ? SDL_TRUE : SDL_FALSE);

            /*
            ** When grabbing with raw input, move in-game cursor where the real cursor was and vice versa.
            */
            if (Settings.Mouse.RawInput) {
                if (hwcursor.Clip) {
                    int x, y;
                    SDL_GetMouseState(&x, &y);
                    hwcursor.X = x / hwcursor.ScaleX;
                    hwcursor.Y = y / hwcursor.ScaleY;
                } else {
                    SDL_WarpMouseInWindow(window, hwcursor.X * hwcursor.ScaleX, hwcursor.Y * hwcursor.ScaleY);
                }
            }
        } else {
            SDL_SetWindowGrab(window, SDL_TRUE);
            relative = SDL_SetRelativeMouseMode(Settings.Mouse.RawInput ? SDL_TRUE : SDL_FALSE);
        }
#else
        SDL_SetWindowGrab(window, SDL_TRUE);
        relative = SDL_SetRelativeMouseMode(Settings.Mouse.RawInput ? SDL_TRUE : SDL_FALSE);
#endif
        if (relative < 0) {
            DBG_ERROR("Raw input not supported, disabling.");
            Settings.Mouse.RawInput = false;
        }
    }
}

void Move_Video_Mouse(float xrel, float yrel)
{
    if (Keyboard->Is_Gamepad_Active() || hwcursor.Clip || !Settings.Video.Windowed) {
        hwcursor.X += xrel * (Settings.Mouse.Sensitivity / 100.0f);
        hwcursor.Y += yrel * (Settings.Mouse.Sensitivity / 100.0f);
    }

    if (hwcursor.X >= hwcursor.GameW) {
        hwcursor.X = hwcursor.GameW - 1;
    } else if (hwcursor.X < 0) {
        hwcursor.X = 0;
    }

    if (hwcursor.Y >= hwcursor.GameH) {
        hwcursor.Y = hwcursor.GameH - 1;
    } else if (hwcursor.Y < 0) {
        hwcursor.Y = 0;
    }
}

// The pointer in game pixels on the screen (Get_Video_Mouse maps it into the magnified map, see mapzoom.h)
static void Get_Video_Mouse_Screen(int& x, int& y)
{
    if (Keyboard->Is_Gamepad_Active() || (Settings.Mouse.RawInput && (hwcursor.Clip || !Settings.Video.Windowed))) {
        x = hwcursor.X;
        y = hwcursor.Y;
    } else {
        float scale_x, scale_y;
        Get_Video_Scale(scale_x, scale_y);
        SDL_GetMouseState(&x, &y);
        x /= scale_x;
        y /= scale_y;
    }
}

void Get_Video_Mouse(int& x, int& y)
{
    Get_Video_Mouse_Screen(x, y);
    Map_Zoom_To_Game(x, y);
}

/*
** The map zoom (mapzoom.h): the view, drawn in the top left part of the tactical area, magnified over the whole area.
** tex_scale: the texture's pixels per game pixel.
*/
static void Render_Map_Zoom(SDL_Texture* tex, float tex_scale_x, float tex_scale_y, const int zoom[6])
{
    const float sx = float(render_dst.w) / hwcursor.GameW, sy = float(render_dst.h) / hwcursor.GameH;
    const SDL_Rect src = {int(zoom[0] * tex_scale_x), int(zoom[1] * tex_scale_y), int(zoom[4] * tex_scale_x), int(zoom[5] * tex_scale_y)};
    const SDL_FRect dst = {render_dst.x + zoom[0] * sx, render_dst.y + zoom[1] * sy, zoom[2] * sx, zoom[3] * sy};
    SDL_RenderCopyF(renderer, tex, &src, &dst);
}

/***********************************************************************************************
 * Reset_Video_Mode -- Resets video mode and deletes Direct Draw Object                        *
 *                                                                                             *
 * INPUT:		none                                                                            *
 *                                                                                             *
 * OUTPUT:     none                                                                            *
 *                                                                                             *
 * WARNINGS:                                                                                   *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *   09/26/1995 PWG : Created.                                                                 *
 *=============================================================================================*/
void Reset_Video_Mode(void)
{
    if (hwcursor.Pending) {
        SDL_FreeCursor(hwcursor.Pending);
        hwcursor.Pending = nullptr;
    }

    if (hwcursor.Current) {
        SDL_FreeCursor(hwcursor.Current);
        hwcursor.Current = nullptr;
    }

    if (hwcursor.Surface) {
        SDL_FreeSurface(hwcursor.Surface);
        hwcursor.Surface = nullptr;
    }

    smooth_compositor.Clear();
    gpu_compositor.Clear();
    plain_frame.Clear();
    RenderLayers::Invalidate();
    SDL_DestroyRenderer(renderer);
    renderer = nullptr;

    SDL_FreePalette(palette);
    palette = nullptr;

    SDL_DestroyWindow(window);
    window = nullptr;

    Keyboard->Close_Controller();
}

static void Update_HWCursor()
{
    float scale_x = 1.0f;
    float scale_y = 1.0f;
    int scaled_w = hwcursor.W;
    int scaled_h = hwcursor.H;

    /*
    ** Pre-scale cursor *only* if we are not emulating a hw cursor.
    */
    if (Settings.Video.HardwareCursor) {
        scale_x = hwcursor.ScaleX;
        scale_y = hwcursor.ScaleY;
        scaled_w *= scale_x;
        scaled_h *= scale_y;
    }

    /*
    ** Allocate or reallocate surface if it has the wrong size.
    */
    if (hwcursor.Surface == nullptr || hwcursor.Surface->w != scaled_w || hwcursor.Surface->h != scaled_h) {
        if (hwcursor.Surface) {
            SDL_FreeSurface(hwcursor.Surface);
        }

        /*
        ** Real HW cursor needs to be scaled up. Emulated can use original cursor data.
        */
        if (Settings.Video.HardwareCursor) {
            hwcursor.Surface = SDL_CreateRGBSurfaceWithFormat(0, scaled_w, scaled_h, 8, SDL_PIXELFORMAT_INDEX8);
        } else {
            hwcursor.Surface =
                SDL_CreateRGBSurfaceFrom(hwcursor.Raw, hwcursor.W, hwcursor.H, 8, hwcursor.W, 0, 0, 0, 0);
        }

        SDL_SetSurfacePalette(hwcursor.Surface, palette);
        SDL_SetColorKey(hwcursor.Surface, SDL_TRUE, 0);
    }

    /*
    ** Prepare HW cursor by scaling up and creating the SDL version.
    */
    if (Settings.Video.HardwareCursor) {
        uint8_t* src = (uint8_t*)hwcursor.Raw;
        uint8_t* dst = (uint8_t*)hwcursor.Surface->pixels;
        int src_pitch = hwcursor.W;
        int dst_pitch = hwcursor.Surface->pitch;

        for (int y = 0; y < scaled_h; y++) {
            for (int x = 0; x < scaled_w; x++) {
                dst[dst_pitch * y + x] = src[src_pitch * (int)(y / scale_y) + (int)(x / scale_x)];
            }
        }

        if (hwcursor.Pending) {
            SDL_FreeCursor(hwcursor.Pending);
        }

        /*
        ** Queue new cursor to be set during frame flip.
        */
        hwcursor.Pending =
            SDL_CreateColorCursor(hwcursor.Surface, hwcursor.HotX * hwcursor.ScaleX, hwcursor.HotY * hwcursor.ScaleY);
    }
    ++hwcursor.Version;
}

void Set_Video_Cursor(void* cursor, int w, int h, int hotx, int hoty)
{
    hwcursor.Raw = cursor;
    hwcursor.W = w;
    hwcursor.H = h;
    hwcursor.HotX = hotx;
    hwcursor.HotY = hoty;

    Update_HWCursor();
}

/***********************************************************************************************
 * Get_Free_Video_Memory -- returns amount of free video memory                                *
 *                                                                                             *
 *                                                                                             *
 *                                                                                             *
 * INPUT:    Nothing                                                                           *
 *                                                                                             *
 * OUTPUT:   bytes of available video RAM                                                      *
 *                                                                                             *
 * WARNINGS: None                                                                              *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *    11/29/95 12:52PM ST : Created                                                            *
 *=============================================================================================*/
unsigned int Get_Free_Video_Memory(void)
{
    return 1000000000;
}

/***********************************************************************************************
 * Get_Video_Hardware_Caps -- returns bitmask of direct draw video hardware support            *
 *                                                                                             *
 *                                                                                             *
 *                                                                                             *
 * INPUT:    Nothing                                                                           *
 *                                                                                             *
 * OUTPUT:   hardware flags                                                                    *
 *                                                                                             *
 * WARNINGS: Must call Set_Video_Mode 1st to create the direct draw object                     *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *    1/12/96 9:14AM ST : Created                                                              *
 *=============================================================================================*/
unsigned Get_Video_Hardware_Capabilities(void)
{
    return VIDEO_BLITTER;
}

/***********************************************************************************************
 * Wait_Vert_Blank -- Waits for the start (leading edge) of a vertical blank                   *
 *                                                                                             *
 * INPUT:                                                                                      *
 *                                                                                             *
 * OUTPUT:                                                                                     *
 *                                                                                             *
 * WARNINGS:                                                                                   *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *=============================================================================================*/
void Wait_Vert_Blank(void)
{
}

/***********************************************************************************************
 * Set_Palette -- set a direct draw palette                                                    *
 *                                                                                             *
 *                                                                                             *
 *                                                                                             *
 * INPUT:    ptr to 768 rgb palette bytes                                                      *
 *                                                                                             *
 * OUTPUT:   Nothing                                                                           *
 *                                                                                             *
 * WARNINGS: None                                                                              *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *    10/11/95 3:33PM ST : Created                                                             *
 *=============================================================================================*/
void Set_DD_Palette(void* rpalette)
{
    SDL_Color colors[256];

    unsigned char* rcolors = (unsigned char*)rpalette;
    for (int i = 0; i < 256; i++) {
        colors[i].r = (unsigned char)rcolors[i * 3] << 2;
        colors[i].g = (unsigned char)rcolors[i * 3 + 1] << 2;
        colors[i].b = (unsigned char)rcolors[i * 3 + 2] << 2;
        colors[i].a = 0xFF;
    }

    /*
    ** First color is transparent. This needs to be set so that hardware cursor has transparent
    ** surroundings when converting from 8-bit to 32-bit.
    */
    colors[0].a = 0;

    SDL_SetPaletteColors(palette, colors, 0, 256);

    /*
    ** Cursor needs to be updated when palette changes.
    */
    Update_HWCursor();
}

/***********************************************************************************************
 * Wait_Blit -- waits for the DirectDraw blitter to become idle                                *
 *                                                                                             *
 *                                                                                             *
 *                                                                                             *
 * INPUT:    Nothing                                                                           *
 *                                                                                             *
 * OUTPUT:   Nothing                                                                           *
 *                                                                                             *
 * WARNINGS: None                                                                              *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *   07-25-95 03:53pm ST : Created                                                             *
 *=============================================================================================*/

void Wait_Blit(void)
{
}

/***********************************************************************************************
 * SMC::SurfaceMonitorClass -- constructor for surface monitor class                           *
 *                                                                                             *
 *                                                                                             *
 *                                                                                             *
 * INPUT:    Nothing                                                                           *
 *                                                                                             *
 * OUTPUT:   Nothing                                                                           *
 *                                                                                             *
 * WARNINGS: None                                                                              *
 *                                                                                             *
 * HISTORY:                                                                                    *
 *    11/3/95 3:23PM ST : Created                                                              *
 *=============================================================================================*/

SurfaceMonitorClass::SurfaceMonitorClass()
{
    SurfacesRestored = false;
}

/*
** VideoSurfaceDDraw
*/
class VideoSurfaceSDL2;
static VideoSurfaceSDL2* frontSurface = nullptr;

class VideoSurfaceSDL2 : public VideoSurface
{
public:
    VideoSurfaceSDL2(int w, int h, GBC_Enum flags)
        : flags(flags)
        , windowSurface(nullptr)
    {
        surface = SDL_CreateRGBSurface(0, w, h, 8, 0, 0, 0, 0);
        SDL_SetSurfacePalette(surface, palette);

        if (flags & GBC_VISIBLE) {
            windowSurface = SDL_CreateRGBSurfaceWithFormat(0, w, h, SDL_BITSPERPIXEL(pixel_format), pixel_format);
            frontSurface = this;
        }
    }

    virtual ~VideoSurfaceSDL2()
    {
        if (detailTexture) SDL_DestroyTexture(detailTexture);
        if (cursorTexture) SDL_DestroyTexture(cursorTexture);
        if (frontSurface == this) {
            frontSurface = nullptr;
            plain_frame.Clear();
        }

        SDL_FreeSurface(surface);

        if (windowSurface) {
            SDL_FreeSurface(windowSurface);
        }
    }

    virtual void* GetData() const
    {
        return surface->pixels;
    }
    virtual int GetPitch() const
    {
        return surface->pitch;
    }
    virtual bool IsAllocated() const
    {
        return false;
    }

    virtual void AddAttachedSurface(VideoSurface* surface)
    {
    }

    virtual bool IsReadyToBlit()
    {
        return true;
    }

    virtual bool LockWait()
    {
        return (SDL_LockSurface(surface) == 0);
    }

    virtual bool Unlock()
    {
        SDL_UnlockSurface(surface);
        return true;
    }

    virtual void Blt(const Rect& destRect, VideoSurface* src, const Rect& srcRect, bool mask)
    {
        if (this == frontSurface) RenderLayers::Invalidate();
        SDL_BlitSurface(((VideoSurfaceSDL2*)src)->surface, (SDL_Rect*)(&srcRect), surface, (SDL_Rect*)&destRect);
    }

    virtual void FillRect(const Rect& rect, unsigned char color)
    {
        if (this == frontSurface) RenderLayers::Invalidate();
        SDL_Rect rectSDL = {rect.X, rect.Y, rect.Width + 1, rect.Height + 1};
        SDL_FillRect(surface, &rectSDL, color);
    }

    void RenderSurface()
    {
        if (Settings.Video.HardwareCursor) {
            /*
            ** Swap cursor before a frame is drawn. This reduces flickering when it's done only once per frame.
            */
            if (hwcursor.Pending) {
                SDL_SetCursor(hwcursor.Pending);

                if (hwcursor.Current) {
                    SDL_FreeCursor(hwcursor.Current);
                }

                hwcursor.Current = hwcursor.Pending;
                hwcursor.Pending = nullptr;
            }

            /*
            ** Update hardware cursor visibility.
            */
            SDL_ShowCursor(!Get_Mouse_State());
        }

        SDL_RenderClear(renderer);
        int zoom[6];
        const bool world_frame = Settings.Video.SmoothMotion && RenderLayers::frame.ready;
        const bool zoomed = Map_Zoom_Begin_Frame(world_frame, zoom[0], zoom[1], zoom[2], zoom[3], zoom[4], zoom[5]);
        // the smooth motion's composition (on the GPU unless asked otherwise), else the frame as it is: converted and
        // uploaded only then, and only when it changed
        const bool composed = GpuCompositor::Wanted() ? gpu_compositor.Render(zoomed ? zoom : nullptr)
                                                      : smooth_compositor.Render(zoomed ? zoom : nullptr);
        if (!composed) {
            SDL_Texture* texture = plain_frame.Get(surface, windowSurface);
            SDL_RenderCopy(renderer, texture, NULL, &render_dst);
            if (zoomed) {
                Render_Map_Zoom(texture, 1.0f, 1.0f, zoom);
            }
        }
        RenderDetails();
        RenderCursor();
        Present();
    }

private:
    // Native sidebar art must also work at unlimited simulation speed and with
    // motion interpolation disabled. Validate against the live final raster so
    // menus, tooltips and mission transitions still take precedence.
    void RenderDetails()
    {
        const auto& details = RenderLayers::frame.details;
        if (details.empty()) return;
        int cellWidth = 0, cellHeight = 0;
        for (const auto& detail : details) {
            cellWidth = std::max(cellWidth, detail.source_width);
            cellHeight = std::max(cellHeight, detail.source_height);
        }
        const int atlasHeight = cellHeight * int(details.size());
        bool fresh = false;
        if (!detailTexture || detailWidth != cellWidth || detailHeight != atlasHeight) {
            if (detailTexture) SDL_DestroyTexture(detailTexture);
            detailWidth = cellWidth; detailHeight = atlasHeight;
            detailTexture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA32,
                                              SDL_TEXTUREACCESS_STREAMING, cellWidth, atlasHeight);
            if (!detailTexture) return;
            SDL_SetTextureScaleMode(detailTexture, SDL_ScaleModeNearest);
            fresh = true;
        }
        detailPixels.resize(cellWidth * atlasHeight);
        for (size_t i = 0; i < details.size(); ++i) {
            const auto& detail = details[i];
            for (int y = 0; y < detail.source_height; ++y) for (int x = 0; x < detail.source_width; ++x) {
                const auto color = palette->colors[detail.pixels[y * detail.source_width + x]];
                unsigned char rgba[4] = {color.r, color.g, color.b, 255};
                std::memcpy(&detailPixels[(i * cellHeight + y) * cellWidth + x], rgba, 4);
            }
        }
        // (uploaded when the art or the palette changed: it was every frame shown)
        if (fresh || detailPixels != detailUploaded) {
            if (SDL_UpdateTexture(detailTexture, nullptr, detailPixels.data(), cellWidth * 4) != 0) return;
            detailUploaded = detailPixels;
        }
        const float sx = float(render_dst.w) / surface->w, sy = float(render_dst.h) / surface->h;
        for (size_t i = 0; i < details.size(); ++i) {
            const auto& detail = details[i];
            if (!RenderLayers::Detail_Visible(detail, static_cast<unsigned char*>(surface->pixels),
                                               surface->w, surface->h, surface->pitch)) continue;
            SDL_Rect src = {0, int(i) * cellHeight, detail.source_width, detail.source_height};
            SDL_FRect dst = {render_dst.x + detail.x * sx, render_dst.y + detail.y * sy,
                             detail.width * sx, detail.height * sy};
            SDL_RenderCopyF(renderer, detailTexture, &src, &dst);
        }
    }
    void RenderCursor()
    {
        const float sx = float(render_dst.w) / surface->w, sy = float(render_dst.h) / surface->h;
        if (!Settings.Video.HardwareCursor && !Get_Mouse_State() && hwcursor.Surface) {
            // (made again when the cursor, its surface or the palette changed: it was made and destroyed every frame)
            if (!cursorTexture || cursorVersion != hwcursor.Version || cursorSurface != hwcursor.Surface) {
                if (cursorTexture) SDL_DestroyTexture(cursorTexture);
                cursorTexture = SDL_CreateTextureFromSurface(renderer, hwcursor.Surface);
                cursorVersion = hwcursor.Version;
                cursorSurface = hwcursor.Surface;
            }
            if (cursorTexture) {
                int x, y; Get_Video_Mouse_Screen(x, y); // (where it is on the screen, not in the magnified map)
                SDL_FRect dst = {render_dst.x + (x - hwcursor.HotX) * sx,
                                 render_dst.y + (y - hwcursor.HotY) * sy,
                                 hwcursor.Surface->w * sx, hwcursor.Surface->h * sy};
                SDL_RenderCopyF(renderer, cursorTexture, nullptr, &dst);
            }
        }
    }
    SDL_Texture* detailTexture = nullptr;
    int detailWidth = 0, detailHeight = 0;
    std::vector<uint32_t> detailPixels, detailUploaded;
    SDL_Texture* cursorTexture = nullptr;
    unsigned cursorVersion = 0;
    SDL_Surface* cursorSurface = nullptr;
    SDL_Surface* surface;
    SDL_Surface* windowSurface;
    GBC_Enum flags;
};

void Video_Render_Frame()
{
    if (frontSurface) {
        frontSurface->RenderSurface();
    }
}

/*
** Video
*/

Video::Video()
{
}

Video::~Video()
{
}

Video& Video::Shared()
{
    static Video video;
    return video;
}

VideoSurface* Video::CreateSurface(int w, int h, GBC_Enum flags)
{
    return new VideoSurfaceSDL2(w, h, flags);
}
