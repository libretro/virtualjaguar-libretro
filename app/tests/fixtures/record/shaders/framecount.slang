#version 450

// Test fixture (#1274): the frame counter as a colour (red = the low byte, green = the next), whatever the picture is.  It proves the
// order the pictures went through the chain in and the number the first one had.

layout(push_constant) uniform Push {
    vec4 SourceSize;
    vec4 OriginalSize;
    vec4 OutputSize;
    uint FrameCount;
} params;

layout(std140, set = 0, binding = 0) uniform UBO {
    mat4 MVP;
} global;

#pragma stage vertex
layout(location = 0) in vec4 Position;
layout(location = 1) in vec2 TexCoord;
layout(location = 0) out vec2 vTexCoord;

void main() {
    gl_Position = global.MVP * Position;
    vTexCoord = TexCoord;
}

#pragma stage fragment
layout(location = 0) in vec2 vTexCoord;
layout(location = 0) out vec4 FragColor;
layout(set = 0, binding = 2) uniform sampler2D Source;

void main() {
    float keep = texture(Source, vTexCoord).r * 0.0;   // (the picture is sampled so the pass is not optimised into a constant)
    float r = float(params.FrameCount & 255u) / 255.0;
    float g = float((params.FrameCount >> 8u) & 255u) / 255.0;
    FragColor = vec4(r + keep, g, 0.0, 1.0);
}
