/*
 *     Copyright (C) 2022  Filippo Scognamiglio
 *
 *     This program is free software: you can redistribute it and/or modify
 *     it under the terms of the GNU General Public License as published by
 *     the Free Software Foundation, either version 3 of the License, or
 *     (at your option) any later version.
 *
 *     This program is distributed in the hope that it will be useful,
 *     but WITHOUT ANY WARRANTY; without even the implied warranty of
 *     MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *     GNU General Public License for more details.
 *
 *     You should have received a copy of the GNU General Public License
 *     along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#ifndef LIBRETRODROID_SHADERMANAGER_H
#define LIBRETRODROID_SHADERMANAGER_H

#include <string>
#include <unordered_map>
#include <vector>

namespace libretrodroid {

class ShaderManager {
public:
    struct Pass {
        std::string vertex;
        std::string fragment;
        bool linear;
        float scale;
        bool fpFramebuffer = false;
        bool scaleToViewport = false;

        bool operator==(const ShaderManager::Pass &other) const;
    };

    struct Chain {
        std::vector<Pass> passes;
        bool linearTexture;
        bool usesPrevFrame = false;
        bool hasMixFramesPrefix = false;

        bool operator==(const ShaderManager::Chain &other) const;
        bool operator!=(const ShaderManager::Chain &other) const;
    };

    enum class Type {
        SHADER_DEFAULT = 0,
        SHADER_CRT = 1,
        SHADER_LCD = 2,
        SHADER_SHARP = 3,
        SHADER_UPSCALE_CUT = 4,
        SHADER_UPSCALE_CUT2 = 5,
        SHADER_UPSCALE_CUT3 = 6,
        SHADER_AANN = 7,
        SHADER_PIXEL_AA = 8,
        SHADER_SMUBERSTEP = 9,
        SHADER_PIXELLATE = 10,
        SHADER_SHARP_BILINEAR = 11,
        SHADER_ZFAST_CRT = 12,
        SHADER_FAKE_CRT_GEOM = 13,
        SHADER_CRT_GEOM = 14,
        SHADER_DOT = 15,
        SHADER_LCD_GRID_V2 = 16,
        SHADER_RETRO_V2 = 17,
        SHADER_SUPEREAGLE = 18,
        SHADER_SABR = 19,
        SHADER_MIX_FRAMES = 20,
        SHADER_XBRZ_FREESCALE = 21,
        SHADER_3XBRZ = 22,
        SHADER_SCALEFX = 23,
        SHADER_FIDELITYFX_CAS = 24,
        SHADER_SCALEFX_HYBRID = 25,
        SHADER_SCALEFX_RAA = 26,
    };

    struct Config {
        Type type;
        std::unordered_map<std::string, std::string> params;

        inline bool operator==(const Config& other) {
            return type == other.type && params == other.params;
        }
    };

private:
    static const std::string defaultShaderVertex;

    static const std::string defaultShaderFragment;
    static const std::string defaultSharpFragment;
    static const std::string crtShaderFragment;
    static const std::string lcdShaderFragment;

    static const std::string phase1TexVertex;
    static const std::string aannFragment;
    static const std::string pixelAAFragment;
    static const std::string smuberstepFragment;
    static const std::string pixellateFragment;
    static const std::string sharpBilinearFragment;
    static const std::string zfastCrtFragment;
    static const std::string fakeCrtGeomFragment;
    static const std::string crtGeomFragment;
    static const std::string dotFragment;
    static const std::string lcdGridV2Fragment;
    static const std::string retroV2Fragment;
    static const std::string superEagleFragment;
    static const std::string sabrFragment;
    static const std::string mixFramesFragment;
    static const std::string sharpBilinearPreviousPassFragment;
    static const std::string xbrzDetectPass0Fragment;
    static const std::string xbrzFreescaleFragment;
    static const std::string xbrz3xPass0Fragment;
    static const std::string scalefxPass0Fragment;
    static const std::string scalefxPass1Fragment;
    static const std::string scalefxPass2Fragment;
    static const std::string scalefxPass3Fragment;
    static const std::string scalefxPass4Fragment;
    static const std::string scalefxPass4HybridFragment;
    static const std::string raaPost3xPass0Fragment;
    static const std::string raaPost3xPass1Fragment;
    static const std::string fidelityFxCasFragment;
    static const std::string fidelityFxCasPostFragment;
    static const std::unordered_map<std::string, std::string> fidelityFxCasParams;

    static const std::unordered_map<std::string, std::string> cutUpscaleParams;
    static const std::string cutUpscaleVertex;
    static const std::string cutUpscaleFragment;

    static const std::unordered_map<std::string, std::string> cut2UpscaleParams;
    static const std::string cut2UpscalePass0Vertex;
    static const std::string cut2UpscalePass0Fragment;
    static const std::string cut2UpscalePass1Vertex;
    static const std::string cut2UpscalePass1Fragment;

    static const std::unordered_map<std::string, std::string> cut3UpscaleParams;
    static const std::string cut3UpscalePass0Vertex;
    static const std::string cut3UpscalePass0Fragment;
    static const std::string cut3UpscalePass1Vertex;
    static const std::string cut3UpscalePass1Fragment;
    static const std::string cut3UpscalePass2Vertex;
    static const std::string cut3UpscalePass2Fragment;

private:
    static Chain getBaseShaderChain(const Config& config);
    static std::string buildRaaPost3xFragment(bool horizontal);

    static std::string buildDefines(
        std::unordered_map<std::string, std::string> baseParams,
        std::unordered_map<std::string, std::string> customParams
    );

public:
    static Chain getShader(const Config& config);
    static Pass getPassthroughCropPass();
};

}

#endif //LIBRETRODROID_SHADERMANAGER_H
