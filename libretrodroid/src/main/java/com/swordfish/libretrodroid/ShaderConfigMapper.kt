package com.swordfish.libretrodroid

internal object ShaderConfigMapper {
    fun build(config: ShaderConfig): GLRetroShader {
        return when (config) {
            is ShaderConfig.Default -> GLRetroShader(LibretroDroid.SHADER_DEFAULT)
            is ShaderConfig.CRT -> GLRetroShader(LibretroDroid.SHADER_CRT)
            is ShaderConfig.LCD -> GLRetroShader(LibretroDroid.SHADER_LCD)
            is ShaderConfig.Sharp -> GLRetroShader(LibretroDroid.SHADER_SHARP)
            is ShaderConfig.AANN -> GLRetroShader(LibretroDroid.SHADER_AANN)
            is ShaderConfig.PixelAA -> GLRetroShader(LibretroDroid.SHADER_PIXEL_AA)
            is ShaderConfig.Smuberstep -> GLRetroShader(LibretroDroid.SHADER_SMUBERSTEP)
            is ShaderConfig.Pixellate -> GLRetroShader(LibretroDroid.SHADER_PIXELLATE)
            is ShaderConfig.SharpBilinear -> GLRetroShader(LibretroDroid.SHADER_SHARP_BILINEAR)
            is ShaderConfig.ZFastCRT -> GLRetroShader(LibretroDroid.SHADER_ZFAST_CRT)
            is ShaderConfig.FakeCRTGeom -> GLRetroShader(LibretroDroid.SHADER_FAKE_CRT_GEOM)
            is ShaderConfig.CRTGeom -> GLRetroShader(LibretroDroid.SHADER_CRT_GEOM)
            is ShaderConfig.DOT -> GLRetroShader(LibretroDroid.SHADER_DOT)
            is ShaderConfig.LCDGridV2 -> GLRetroShader(LibretroDroid.SHADER_LCD_GRID_V2)
            is ShaderConfig.RetroV2 -> GLRetroShader(LibretroDroid.SHADER_RETRO_V2)
            is ShaderConfig.SuperEagle -> GLRetroShader(LibretroDroid.SHADER_SUPEREAGLE)
            is ShaderConfig.SABR -> GLRetroShader(LibretroDroid.SHADER_SABR)
            is ShaderConfig.MixFrames -> GLRetroShader(LibretroDroid.SHADER_MIX_FRAMES)
            is ShaderConfig.XBRZFreescale -> GLRetroShader(LibretroDroid.SHADER_XBRZ_FREESCALE)
            is ShaderConfig.ThreeXBRZ -> GLRetroShader(LibretroDroid.SHADER_3XBRZ)
            is ShaderConfig.ScaleFX -> GLRetroShader(LibretroDroid.SHADER_SCALEFX)
            is ShaderConfig.ScaleFXHybrid -> GLRetroShader(LibretroDroid.SHADER_SCALEFX_HYBRID)
            is ShaderConfig.ScaleFXRAA -> GLRetroShader(LibretroDroid.SHADER_SCALEFX_RAA)
            is ShaderConfig.FidelityFXCAS -> GLRetroShader(
                LibretroDroid.SHADER_FIDELITYFX_CAS,
                buildParams(
                    LibretroDroid.SHADER_PARAM_CAS_STRENGTH to toParam(
                        (if (config.strength.isFinite()) config.strength else 0.65f).coerceIn(0f, 1f)
                    ),
                )
            )
            is ShaderConfig.WithMotionBlur -> {
                val baseShader = build(config.base)
                GLRetroShader(
                    baseShader.type,
                    baseShader.params + (LibretroDroid.SHADER_PARAM_MIX_FRAMES to "1"),
                )
            }
            is ShaderConfig.WithCAS -> {
                val baseShader = build(config.base)
                GLRetroShader(
                    baseShader.type,
                    baseShader.params + mapOf(
                        LibretroDroid.SHADER_PARAM_CAS_SHARPEN to "1",
                        LibretroDroid.SHADER_PARAM_CAS_STRENGTH to toParam(
                            (if (config.strength.isFinite()) config.strength else 0.65f).coerceIn(0f, 1f)
                        ),
                    ),
                )
            }
            is ShaderConfig.CUT -> GLRetroShader(
                LibretroDroid.SHADER_UPSCALE_CUT,
                buildParams(
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_USE_DYNAMIC_BLEND to toParam(config.useDynamicBlend),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MIN_CONTRAST_EDGE to toParam(config.blendMinContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MAX_CONTRAST_EDGE to toParam(config.blendMaxContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MIN_SHARPNESS to toParam(config.blendMinSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_BLEND_MAX_SHARPNESS to toParam(config.blendMaxSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_STATIC_BLEND_SHARPNESS to toParam(config.staticSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_EDGE_USE_FAST_LUMA to toParam(config.edgeUseFastLuma),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_EDGE_MIN_VALUE to toParam(config.edgeMinValue),
                    LibretroDroid.SHADER_UPSCALE_CUT_PARAM_EDGE_MIN_CONTRAST to toParam(config.edgeMinContrast),
                )
            )

            is ShaderConfig.CUT2 -> GLRetroShader(
                LibretroDroid.SHADER_UPSCALE_CUT2,
                buildParams(
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_USE_DYNAMIC_BLEND to toParam(config.useDynamicBlend),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MIN_CONTRAST_EDGE to toParam(config.blendMinContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MAX_CONTRAST_EDGE to toParam(config.blendMaxContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MIN_SHARPNESS to toParam(config.blendMinSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_BLEND_MAX_SHARPNESS to toParam(config.blendMaxSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_STATIC_BLEND_SHARPNESS to toParam(config.staticSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_EDGE_USE_FAST_LUMA to toParam(config.edgeUseFastLuma),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_SOFT_EDGES_SHARPENING to toParam(config.softEdgesSharpening),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_SOFT_EDGES_SHARPENING_AMOUNT to toParam(config.softEdgesSharpeningAmount),
                    LibretroDroid.SHADER_UPSCALE_CUT2_PARAM_HARD_EDGES_SEARCH_MAX_ERROR to toParam(config.hardEdgesSearchMaxError),
                )
            )

            is ShaderConfig.CUT3 -> GLRetroShader(
                LibretroDroid.SHADER_UPSCALE_CUT3,
                buildParams(
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_USE_DYNAMIC_BLEND to toParam(config.useDynamicBlend),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MIN_CONTRAST_EDGE to toParam(config.blendMinContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MAX_CONTRAST_EDGE to toParam(config.blendMaxContrastEdge),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MIN_SHARPNESS to toParam(config.blendMinSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_BLEND_MAX_SHARPNESS to toParam(config.blendMaxSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_STATIC_BLEND_SHARPNESS to toParam(config.staticSharpness),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_EDGE_USE_FAST_LUMA to toParam(config.edgeUseFastLuma),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_SOFT_EDGES_SHARPENING to toParam(config.softEdgesSharpening),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_SOFT_EDGES_SHARPENING_AMOUNT to toParam(config.softEdgesSharpeningAmount),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_HARD_EDGES_SEARCH_MAX_ERROR to toParam(config.hardEdgesSearchMaxError),
                    LibretroDroid.SHADER_UPSCALE_CUT3_PARAM_HARD_EDGES_SEARCH_MAX_DISTANCE to toParam(config.hardEdgesSearchMaxDistance),
                )
            )
        }
    }

    private fun toParam(param: Float): String {
        return param.toString()
    }

    private fun toParam(param: Boolean): String {
        return if (param) {
            "1"
        } else {
            "0"
        }
    }

    private fun toParam(param: Int): String {
        return param.toString()
    }

    private fun buildParams(vararg pairs: Pair<String, String?>): Map<String, String> {
        return pairs
            .filter { (key, value) -> value != null }
            .associate { (key, value) -> key to value!! }
    }
}
