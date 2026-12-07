#include "davinci_element.h"

namespace davinci::scene {

DaVinciElement::DaVinciElement(MeshHandle mesh, ShaderHandle shader, TextureHandle texture)
    : mesh_(mesh), shader_(shader), texture_(texture) {}

} // namespace davinci::scene
