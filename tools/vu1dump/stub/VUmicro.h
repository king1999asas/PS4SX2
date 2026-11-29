#pragma once
struct FakeCpu { bool IsInterpreter = false; };
static FakeCpu s_fake_cpu; static FakeCpu* CpuVU1 = &s_fake_cpu;
union FakeVec { float F[4]; struct { float x, y, z, w; } f; uint32_t UL[4]; };
union FakeVI { uint32_t UL; float F; };
struct FakeVU { FakeVec VF[32]; FakeVI VI[32]; FakeVec ACC; };
static FakeVU VU1;
namespace R5900 {
static const char* const COP2_REG_FP[32] ={
	"vf00","vf01","vf02","vf03","vf04","vf05","vf06","vf07","vf08","vf09","vf10","vf11","vf12","vf13","vf14","vf15",
	"vf16","vf17","vf18","vf19","vf20","vf21","vf22","vf23","vf24","vf25","vf26","vf27","vf28","vf29","vf30","vf31"};
static const char* const COP2_REG_CTL[32] ={
	"vi00","vi01","vi02","vi03","vi04","vi05","vi06","vi07","vi08","vi09","vi10","vi11","vi12","vi13","vi14","vi15",
	"Status","MACflag","ClipFlag","c2c19","R","I","Q","c2c23","c2c24","c2c25","TPC","CMSAR0","FBRST","VPU-STAT","c2c30","CMSAR1"};
static const char* const COP2_VFnames[4] = { "x", "y", "z", "w" };
}
enum { REG_STATUS_FLAG = 16, REG_MAC_FLAG = 17, REG_CLIP_FLAG = 18, REG_R = 20, REG_I = 21, REG_Q = 22, REG_P = 23, REG_TPC = 26 };
