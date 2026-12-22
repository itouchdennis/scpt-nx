#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "gpu/shaders.h"

// The shaders the game's draws are known to need, so they can be built ahead of the first draw that wants one
// (shader_list.inc, made by tools/shader_list.py from what a run recorded). A row names a vertex program or a pixel
// shader of the game by its hash alone, with the state it was drawn with; the program itself comes from the game when
// it creates it, while a level loads. The menu's process has none of them and builds the rest meanwhile, in the order
// of the campaign.
namespace gpu::shader_list {

// the title created a shader: the rows for it can be made now (any thread)
void OnVertexProgram(const std::vector<uint32_t>& program);
void OnPixelShader(const uint32_t* def);

// the title opened a file: a level's own rows come first from then on
void OnFile(std::string_view path);

// the renderer that builds them: wake is called when there is more to take. The rows without a program come at once
void Start(std::function<void()> wake);
// own: only the rows of the level being played and of the shaders the title made for it (in the menu: all)
bool Waiting(bool own);
struct Source {
    std::string hlsl;
    bool vertex = false;
};
// the next row's HLSL; false: none left for now. Done after each one taken; true: that was the last
bool Take(Source& out, bool own);
bool Done();
// the port leaves (a level is a process of its own): no more rows, and those being built end first, a moment
void Stop();

// SCPT_SHADER_LIST=file: a draw's shaders, a row each, for tools/shader_list.py
bool Recording();
void RecordProgram(const std::vector<uint32_t>& program, uint16_t regs, uint64_t decode, bool quad);
void RecordFixed(uint16_t regs, bool pretransformed, uint64_t decode, bool quad, const FixedKey& f);
void RecordPixel(const PixelKey& k);

}  // namespace gpu::shader_list
