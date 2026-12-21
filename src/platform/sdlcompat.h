// SDL3 compatibility helpers: small SDL2-style wrappers for the call shapes
// used throughout the host (integer SDL_Rect drawing, memory RWops, UTF-8 TTF
// helpers, renderer read-back).  Keeping these here lets the bulk of the
// rendering code stay unchanged after the SDL2 -> SDL3 port.
#pragma once

#include <SDL3/SDL.h>
#include <SDL3_image/SDL_image.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <cstring>
#include <vector>

#ifndef SDL_TRUE
#define SDL_TRUE true
#define SDL_FALSE false
#endif
typedef bool SDL_bool;

static inline SDL_FRect sdl_frect(const SDL_Rect &r)
{
    return SDL_FRect{(float)r.x, (float)r.y, (float)r.w, (float)r.h};
}
static inline SDL_Rect sdl_rect(const SDL_FRect &r)
{
    return SDL_Rect{(int)r.x, (int)r.y, (int)r.w, (int)r.h};
}

// --- drawing (SDL2 SDL_Rect -> SDL3 SDL_FRect) -----------------------------
static inline bool SDL_RenderCopy(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *src, const SDL_Rect *dst)
{
    SDL_FRect fs, fd;
    if (src) fs = sdl_frect(*src);
    if (dst) fd = sdl_frect(*dst);
    return SDL_RenderTexture(r, t, src ? &fs : nullptr, dst ? &fd : nullptr);
}
static inline bool SDL_RenderCopyEx(SDL_Renderer *r, SDL_Texture *t, const SDL_Rect *src, const SDL_Rect *dst,
                                    double angle, const SDL_Point *center, SDL_FlipMode flip)
{
    SDL_FRect fs, fd;
    SDL_FPoint fc;
    if (src) fs = sdl_frect(*src);
    if (dst) fd = sdl_frect(*dst);
    if (center) fc = SDL_FPoint{(float)center->x, (float)center->y};
    return SDL_RenderTextureRotated(r, t, src ? &fs : nullptr, dst ? &fd : nullptr, angle, center ? &fc : nullptr, flip);
}
static inline bool SDL_RenderFillRect(SDL_Renderer *r, const SDL_Rect *rc)
{
    SDL_FRect f = sdl_frect(*rc);
    return SDL_RenderFillRect(r, &f);
}
static inline bool SDL_RenderDrawRect(SDL_Renderer *r, const SDL_Rect *rc)
{
    SDL_FRect f = sdl_frect(*rc);
    return SDL_RenderRect(r, &f);
}

// --- render state -----------------------------------------------------------
static inline bool SDL_GetRendererOutputSize(SDL_Renderer *r, int *w, int *h)
{
    return SDL_GetCurrentRenderOutputSize(r, w, h);
}
static inline bool SDL_RenderSetViewport(SDL_Renderer *r, const SDL_Rect *rect) { return SDL_SetRenderViewport(r, rect); }
static inline bool SDL_RenderSetScale(SDL_Renderer *r, float sx, float sy) { return SDL_SetRenderScale(r, sx, sy); }
static inline bool SDL_RenderSetClipRect(SDL_Renderer *r, const SDL_Rect *rect) { return SDL_SetRenderClipRect(r, rect); }
static inline bool SDL_RenderGetClipRect(SDL_Renderer *r, SDL_Rect *rect) { return SDL_GetRenderClipRect(r, rect); }
static inline bool SDL_RenderIsClipEnabled(SDL_Renderer *r) { return SDL_RenderClipEnabled(r); }
static inline SDL_Window *SDL_RenderGetWindow(SDL_Renderer *r) { return SDL_GetRenderWindow(r); }
static inline bool SDL_RenderSetLogicalSize(SDL_Renderer *r, int w, int h)
{
    return SDL_SetRenderLogicalPresentation(r, w, h, SDL_LOGICAL_PRESENTATION_LETTERBOX);
}

// Read the current render target into a tightly packed buffer of the given
// pixel format (SDL2-style API: format/pixels/pitch).  Returns 0 on success.
static inline int sdlReadRenderPixels(SDL_Renderer *ren, const SDL_Rect *rect, SDL_PixelFormat format,
                                      void *pixels, int pitch)
{
    SDL_Surface *s = SDL_RenderReadPixels(ren, rect);
    if (!s) return -1;
    SDL_Surface *c = s;
    if (s->format != format) {
        c = SDL_ConvertSurface(s, format);
        SDL_DestroySurface(s);
        if (!c) return -1;
    }
    int rows = c->h;
    int copyBytes = std::min(pitch, c->pitch);
    for (int y = 0; y < rows; ++y)
        memcpy((uint8_t *)pixels + (size_t)y * pitch, (const uint8_t *)c->pixels + (size_t)y * c->pitch, (size_t)copyBytes);
    SDL_DestroySurface(c);
    return 0;
}

// --- surfaces ---------------------------------------------------------------
static inline SDL_Surface *SDL_CreateRGBSurfaceWithFormat(Uint32 flags, int w, int h, int depth, SDL_PixelFormat format)
{
    (void)flags; (void)depth;
    return SDL_CreateSurface(w, h, format);
}
static inline SDL_Surface *SDL_CreateRGBSurfaceWithFormatFrom(void *pixels, int w, int h, int depth, int pitch,
                                                              SDL_PixelFormat format)
{
    (void)depth;
    return SDL_CreateSurfaceFrom(w, h, format, pixels, pitch);
}
static inline SDL_Surface *SDL_ConvertSurfaceFormat(SDL_Surface *s, SDL_PixelFormat format, Uint32 flags)
{
    (void)flags;
    return SDL_ConvertSurface(s, format);
}
static inline void SDL_FreeSurface(SDL_Surface *s) { SDL_DestroySurface(s); }
static inline bool SDL_BlitScaled(SDL_Surface *src, const SDL_Rect *sr, SDL_Surface *dst, const SDL_Rect *dr)
{
    return SDL_BlitSurfaceScaled(src, sr, dst, dr, SDL_SCALEMODE_LINEAR);
}
static inline bool SDL_FillRect(SDL_Surface *s, const SDL_Rect *r, Uint32 color) { return SDL_FillSurfaceRect(s, r, color); }
static inline Uint32 SDL_MapRGB(SDL_PixelFormat fmt, Uint8 r, Uint8 g, Uint8 b)
{
    return SDL_MapRGB(SDL_GetPixelFormatDetails(fmt), nullptr, r, g, b);
}
static inline Uint32 SDL_MapRGBA(SDL_PixelFormat fmt, Uint8 r, Uint8 g, Uint8 b, Uint8 a)
{
    return SDL_MapRGBA(SDL_GetPixelFormatDetails(fmt), nullptr, r, g, b, a);
}

// --- IO / image -------------------------------------------------------------
using SDL_RWops = SDL_IOStream;
static inline SDL_IOStream *SDL_RWFromConstMem(const void *mem, int size)
{
    return SDL_IOFromConstMem(mem, (size_t)size);
}
static inline SDL_Surface *IMG_Load_RW(SDL_IOStream *io, int freesrc)
{
    return IMG_Load_IO(io, freesrc != 0);
}

// --- SDL_ttf 3 (UTF-8 text helpers) ----------------------------------------
static inline SDL_Surface *TTF_RenderUTF8_Blended(TTF_Font *f, const char *text, SDL_Color col)
{
    return TTF_RenderText_Blended(f, text, strlen(text), col);
}
static inline SDL_Surface *TTF_RenderUTF8_Blended_Wrapped(TTF_Font *f, const char *text, SDL_Color col, Uint32 wrap)
{
    return TTF_RenderText_Blended_Wrapped(f, text, strlen(text), col, (int)wrap);
}
static inline bool SDL_QueryTexture(SDL_Texture *t, SDL_PixelFormat *fmt, int *access, int *w, int *h)
{
    if (fmt) *fmt = SDL_PIXELFORMAT_UNKNOWN;
    if (access) *access = 0;
    float fw = 0, fh = 0;
    if (!SDL_GetTextureSize(t, &fw, &fh)) return false;
    if (w) *w = (int)fw;
    if (h) *h = (int)fh;
    return true;
}
static inline int TTF_SizeUTF8(TTF_Font *f, const char *text, int *w, int *h)
{
    if (!TTF_GetStringSize(f, text, strlen(text), w, h)) return -1;
    return 0;
}
