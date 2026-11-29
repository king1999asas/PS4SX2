// Host tool: disassemble VU1 micro memory read from stdin (16 KiB) as "pc upper | lower" lines.
#include <cstdio>
#include <cstdint>
#include <string>
char* disVU1MicroUF(uint32_t code, uint32_t pc);
char* disVU1MicroLF(uint32_t code, uint32_t pc);
int main()
{
	static uint8_t mem[0x4000];
	size_t n = fread(mem, 1, sizeof(mem), stdin);
	for (uint32_t pc = 0; pc + 8 <= n; pc += 8)
	{
		uint32_t lo, up;
		memcpy(&lo, mem + pc, 4);
		memcpy(&up, mem + pc + 4, 4);
		std::string u = disVU1MicroUF(up, pc);
		std::string l = (up & 0x80000000u) ? std::string(" LOI") : std::string(disVU1MicroLF(lo, pc));
		const char* bits = "";
		std::string b;
		if (up & 0x80000000u) b += "I";
		if (up & 0x40000000u) b += "E";
		if (up & 0x20000000u) b += "M";
		if (up & 0x10000000u) b += "D";
		if (up & 0x08000000u) b += "T";
		(void)bits;
		printf("%04x %08x %08x [%-3s] %-40s |%s\n", pc, up, lo, b.c_str(), u.c_str(), l.c_str());
	}
}
