#pragma once
// Bloom for the Modern lighting (docs/enhanced-graphics.md "Lighting"): a soft glow around the
// brightest parts of the battlefield picture (explosions, muzzle flashes, lamps, sun glints),
// added back over it. SDL_Renderer only (works on every backend with custom blend modes):
// the picture is copied to a quarter (Retina: an eighth) of its size, a threshold is subtracted (dst - t), then it is blurred by
// a chain of linear 2x downsamples with a 4-tap 3 x 3 box at each level and accumulated back up; the
// result is added over the view. ~30 small draws per frame (Retina ~80: the first copy's taps).
// The copy is a tent filter over the scene texels round each glow texel and the blur's taps mix neighbouring texels
// (a single-tap copy and whole-texel blur taps aliased: the glow of pale gravel and headlight cones crawled and
// flickered while the camera moved; owner 2026-11-26). The threshold can be tinted (per channel): the night's moon
// tint, so the moonlit pale ground does not leave only its blue excess as a glow (lilac patches).

struct SDL_Renderer;
struct SDL_Texture;
struct SDL_FRect;

namespace d2k::render {

class Bloom {
public:
    explicit Bloom(SDL_Renderer* r);
    ~Bloom();
    Bloom(const Bloom&) = delete;
    Bloom& operator=(const Bloom&) = delete;

    // Adds the bloom of `scene` (the frame's battlefield; srcW x srcH texels used from its top-left)
    // over `dst` of the current render target. strength 0 = nothing; threshold 0..1 per channel, times
    // tint (rgb, null = white). Restores the render target, viewport and clip. False if the backend cannot do it.
    bool apply(SDL_Texture* scene, int srcW, int srcH, const SDL_FRect& dst, float strength, float threshold,
               const float* tint = nullptr);
    // The blurred glow of `scene` alone (steps 1-3 of apply; render/hdr.* adds it before the tone
    // map): a texture covering the srcW x srcH scene, or null. Restores the target, viewport, clip.
    SDL_Texture* compute(SDL_Texture* scene, int srcW, int srcH, float threshold, const float* tint = nullptr);
    // The threshold's tint for a time of day from its sun colour: white by day, at dawn and dusk; under the blue
    // moonlight a little higher on blue, so the moonlit pale ground's glow is grey, not blue (warm glows unchanged).
    static void nightTint(const float sun[3], float out[3]);

private:
    static constexpr int kLevels = 4;
    bool ensure(int w, int h);
    void release();
    SDL_Renderer* r_;
    SDL_Texture* lv_[kLevels] = {};
    SDL_Texture* tmp_[kLevels] = {};
    SDL_Texture* hTmp_ = nullptr;  // separable horizontal downsample intermediate (lw_[0] x h_)
    SDL_Texture* white_ = nullptr;
    int lw_[kLevels] = {}, lh_[kLevels] = {};
    int w_ = 0, h_ = 0;
    int div_ = 4;  // scene texels per level-0 texel (each axis)
    bool failed_ = false;
};

}  // namespace d2k::render
