// game-music-emu's SPC-700 core with its DSP write hook reporting each write
// (time in SPC clocks within the current frame, register, value) to spc_in.cpp.
namespace conv
{
namespace spc
{
void DspWrite(int time, int addr, int data);
}
}  // namespace conv
#define SPC_DSP_WRITE_HOOK(time, addr, data) ::conv::spc::DspWrite(time, addr, data)
#include "Spc_Cpu.cpp"
