#version 460
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 0) out vec4 outColor;
layout(binding = 0) uniform sampler2D uTex;

void main() {
    // Keep the curved sample inside the picture so the game fills the screen.
    vec2 centered = vUv * 2.0 - 1.0;
    vec2 squared = centered * centered;
    vec2 curved = centered * (1.0 - 0.0075 * (1.0 - squared.yx));
    vec4 picture = texture(uTex, curved * 0.5 + 0.5);
    // Keep the 240-line pitch with a neutral brightness modulation of at most 5%.
    float beam = 0.975 + 0.025 * cos(1507.96447 * vUv.y);
    outColor = vColor * vec4(picture.rgb * beam, picture.a);
}
