#pragma once
#include <imgui.h>

namespace music {
// Album art bounds are normalized to the viewport. Five float4 registers.
struct AmbientFrame {
    ImVec4 art{}, viewport{}, motion{}, primary{}, secondary{};
};
static_assert(sizeof(AmbientFrame)==80);
}

