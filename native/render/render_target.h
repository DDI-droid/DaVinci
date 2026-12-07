#pragma once
// An off-screen render target: an FBO with a color texture + depth buffer.

#include <cstdint>

namespace davinci::render {

class RenderTarget {
public:
    // A HeadlessContext must already be current.
    RenderTarget(int width, int height);
    ~RenderTarget();

    RenderTarget(const RenderTarget&) = delete;
    RenderTarget& operator=(const RenderTarget&) = delete;

    int width() const { return width_; }
    int height() const { return height_; }

    void bind() const;
    void readPixelsRGBA8(uint8_t* out) const; // CPU copy, tests/debugging only

    unsigned int colorTexture() const { return colorTex_; }

private:
    int width_;
    int height_;
    unsigned int fbo_ = 0;
    unsigned int colorTex_ = 0;
    unsigned int depthRb_ = 0;
};

} // namespace davinci::render
