#pragma once

#include <vector>

namespace llama_stub {

struct State {
    int position = 0;
    int clears = 0;
    std::vector<int> decodeStarts;
};

State &state();
void reset();

} // namespace llama_stub
