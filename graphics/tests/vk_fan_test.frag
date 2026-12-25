#version 450
// vk-fan-test (graphics/tests/vk_fan_test.c): the draw's colour, a push constant.
layout(push_constant) uniform Paint {
    vec4 color;
} paint;
layout(location = 0) out vec4 color;

void main() {
    color = paint.color;
}
