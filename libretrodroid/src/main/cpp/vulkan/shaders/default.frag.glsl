#version 450

precision mediump float;

layout(set = 0, binding = 0) uniform mediump sampler2D sourceTexture;

layout(location = 0) in highp vec2 coords;

layout(location = 0) out mediump vec4 fragColor;

void main() {
    mediump vec4 tex = texture(sourceTexture, coords);
    fragColor = vec4(tex.rgb, 1.0);
}
