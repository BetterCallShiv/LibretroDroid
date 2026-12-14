#version 450

layout(push_constant, std430) uniform PushConstants {
    vec4 transform;
    vec2 positions[6];
    vec2 texCoords[6];
} pc;

layout(location = 0) out highp vec2 coords;

void main() {
    vec2 position = pc.positions[gl_VertexIndex];
    coords = pc.texCoords[gl_VertexIndex];
    gl_Position = vec4(
        pc.transform.x * position.x + pc.transform.y * position.y,
        pc.transform.z * position.x + pc.transform.w * position.y,
        0.0,
        1.0
    );
}
