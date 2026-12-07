#pragma once
// The universal GPU-leaf primitive every rendered Element owns one of,
// regardless of which rendering method fills its texture.

#include <cstdint>

namespace davinci::scene {

using MeshHandle = uint32_t;
using ShaderHandle = uint32_t;
using TextureHandle = uint32_t;

// Deliberately dumb: mesh + shader + a persistent texture slot, never
// recreated per frame. All meaning lives in the owning Element; this
// class has no idea what it represents or why it's running.
class DaVinciElement {
public:
    DaVinciElement(MeshHandle mesh, ShaderHandle shader, TextureHandle texture);

    MeshHandle mesh() const { return mesh_; }
    ShaderHandle shader() const { return shader_; }

    // Rewritten in place by whichever rendering method currently feeds it --
    // native draw, decoded hook frames, captured compositor output. Never
    // reallocated on a rewrite.
    TextureHandle texture() const { return texture_; }
    void setTexture(TextureHandle texture) { texture_ = texture; }

private:
    MeshHandle mesh_;
    ShaderHandle shader_;
    TextureHandle texture_;
};

} // namespace davinci::scene
