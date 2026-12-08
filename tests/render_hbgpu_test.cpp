#include <doctest/doctest.h>

#include <hb-gpu.h>
#include <hb.h>

#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// HarfBuzz's GPU encoder is built into the core on every platform: it encodes a glyph outline into a blob.
TEST_CASE("render hb-gpu: an Inter glyph encodes into a blob with its extents") {
    std::ifstream f(std::string(DV_ASSETS_DIR) + "/fonts/InterVariable.ttf", std::ios::binary);
    std::vector<char> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    REQUIRE(!data.empty());
    hb_blob_t* blob = hb_blob_create(data.data(), unsigned(data.size()), HB_MEMORY_MODE_READONLY, nullptr, nullptr);
    hb_face_t* face = hb_face_create(blob, 0);
    hb_font_t* font = hb_font_create(face);
    hb_codepoint_t glyph = 0;
    REQUIRE(hb_font_get_nominal_glyph(font, 'A', &glyph));

    hb_gpu_draw_t* draw = hb_gpu_draw_create_or_fail();
    REQUIRE(draw);
    CHECK(hb_gpu_draw_glyph_or_fail(draw, font, glyph));
    hb_glyph_extents_t extents{};
    hb_blob_t* encoded = hb_gpu_draw_encode(draw, &extents);
    REQUIRE(encoded);
    CHECK(hb_blob_get_length(encoded) > 0);
    CHECK(extents.width > 0);
    CHECK(extents.height < 0);
    CHECK(hb_gpu_shader_source(HB_GPU_SHADER_STAGE_FRAGMENT, HB_GPU_SHADER_LANG_HLSL) != nullptr);

    hb_blob_destroy(encoded);
    hb_gpu_draw_destroy(draw);
    hb_font_destroy(font);
    hb_face_destroy(face);
    hb_blob_destroy(blob);
}
