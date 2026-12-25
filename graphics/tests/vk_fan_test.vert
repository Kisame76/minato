#version 450
// vk-fan-test (graphics/tests/vk_fan_test.c): a 2D position in normalized device coordinates.
layout(location = 0) in vec2 position;

void main() {
    gl_Position = vec4(position, 0.0, 1.0);
}
