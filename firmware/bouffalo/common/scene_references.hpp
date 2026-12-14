// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstring>
#include <iterator>

#include "device/contracts/graphics.hpp"
#include "platform/graphics/guest_scene.hpp"

namespace mpx_port {

class SceneReferences final {
    micropixel::device::TextureAccess retained_{};
    micropixel_texture_handle_t textures_[32]{};
    size_t texture_count_{};
    micropixel_font_handle_t font_handles_[12]{};
    size_t font_count_{};

   public:
    template <typename Fonts>
    void Release(Fonts& fonts) {
        for (size_t i = 0; i < texture_count_; ++i)
            if (retained_.release) retained_.release(retained_.context, textures_[i]);
        for (size_t i = 0; i < font_count_; ++i) fonts.ReleaseSceneFont(font_handles_[i]);
        texture_count_ = font_count_ = 0;
        retained_ = {};
    }

    template <typename Fonts, typename Presenter>
    int32_t Replace(const micropixel::platform::graphics::GuestScene& candidate,
                    const micropixel::device::TextureAccess& t, Fonts& fonts, Presenter present) {
        using micropixel::platform::graphics::GuestSceneNodeKind;
        micropixel_texture_handle_t next_textures[32]{};
        micropixel_font_handle_t next_fonts[12]{};
        size_t next_texture_count = 0, next_font_count = 0;
        for (uint16_t index = 0; index < candidate.NodeCount(); ++index) {
            const auto& node = candidate.Nodes()[index];
            if (node.kind == GuestSceneNodeKind::kTexture ||
                (node.kind == GuestSceneNodeKind::kSpriteBatch && node.texture_handle)) {
                bool exists = false;
                for (size_t k = 0; k < next_texture_count; ++k) exists |= next_textures[k] == node.texture_handle;
                if (!exists) {
                    if (next_texture_count == std::size(next_textures)) return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
                    next_textures[next_texture_count++] = node.texture_handle;
                }
            } else if (node.kind == GuestSceneNodeKind::kText) {
                bool exists = false;
                for (size_t k = 0; k < next_font_count; ++k) exists |= next_fonts[k] == node.font_handle;
                if (!exists) {
                    if (next_font_count == std::size(next_fonts)) return MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
                    next_fonts[next_font_count++] = node.font_handle;
                }
            }
        }
        size_t retained_textures = 0, retained_fonts = 0;
        while (retained_fonts < next_font_count && fonts.RetainSceneFont(next_fonts[retained_fonts])) ++retained_fonts;
        if (retained_fonts == next_font_count)
            while (retained_textures < next_texture_count && t.retain && t.release &&
                   t.retain(t.context, next_textures[retained_textures]))
                ++retained_textures;
        const bool retained = retained_fonts == next_font_count && retained_textures == next_texture_count;
        const int32_t status = retained ? present() : MICROPIXEL_STATUS_RESOURCE_EXHAUSTED;
        if (status != MICROPIXEL_STATUS_OK) {
            for (size_t j = 0; j < retained_fonts; ++j) fonts.ReleaseSceneFont(next_fonts[j]);
            for (size_t j = 0; j < retained_textures; ++j) t.release(t.context, next_textures[j]);
            return status;
        }
        Release(fonts);
        retained_ = t;
        texture_count_ = next_texture_count;
        font_count_ = next_font_count;
        memcpy(textures_, next_textures, next_texture_count * sizeof(*next_textures));
        memcpy(font_handles_, next_fonts, next_font_count * sizeof(*next_fonts));
        return MICROPIXEL_STATUS_OK;
    }
};
}  // namespace mpx_port
