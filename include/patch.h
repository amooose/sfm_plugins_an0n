#pragma once

#include <Windows.h>
#include <cstring>

#define DEFINE_NAKED_HOOK( name ) void* name = NULL; \
void* Ret_##name = NULL; \
__declspec( naked ) void Hook_##name()

#define INITIALIZE_NAKED_HOOK( name, address, pad ) \
name = address; \
Ret_##name = Patch::WriteJump( address, Hook_##name, pad )

namespace Patch
{
	template <size_t N>
	struct Payload
	{
		unsigned char payload[N];
	};

	// writes a jump to trampoline and returns the address immediately following it.
	// 5 bytes (relative jmp) in 32-bit builds, 12 bytes (mov rax + jmp rax) in 64-bit builds.
#if defined(_WIN64)
	static constexpr size_t kJumpLength = 12;
#else
	static constexpr size_t kJumpLength = 5;
#endif
	void* WriteJump( void* address, void* trampoline, int pad );

	// writes arbitrary payload
	template <typename T>
	void WriteData( void* address, const T& data )
	{
		DWORD oldProtect;
		VirtualProtect( address, sizeof( data ), PAGE_EXECUTE_READWRITE, &oldProtect );

		memcpy( address, &data, sizeof( data ) );

		VirtualProtect(address, sizeof(data), oldProtect, &oldProtect);
	}

	// writes nop instructions
	void WriteNoop( void* address, int length );

	// writes string including null terminator
	void WriteString( void* address, const char* string );
	void WriteBytes(void* address, void* data, int size);
	void ReadBytes(void* address, void* buffer, int size);
	bool WriteFilePatch(const char* filename, size_t offset, void* data, size_t size);
	bool ReadFileBytes(const char* filename, size_t offset, void* buffer, size_t size);
}