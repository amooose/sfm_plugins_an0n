// Utility code for 64-bit patching

#include "patch.h"
#include <string.h>
#include <fstream>
#include <stdint.h>

void* Patch::WriteJump(void* address, void* trampoline, int pad)
{
#if defined(_WIN64)
    // 64-bit: a relative jmp can't reach an arbitrary 64-bit address, so use
    // a 12-byte absolute register jump:
    // mov rax, 0x0000000000000000 (48 B8 [8-byte address])
    // jmp rax                     (FF E0)
    const size_t hookLength = 12;
    size_t totalLength = hookLength + pad;

    DWORD oldProtect;
    VirtualProtect(address, totalLength, PAGE_EXECUTE_READWRITE, &oldProtect);

    unsigned char* p = (unsigned char*)address;

    // 1. mov rax, [64-bit absolute address] -> 0x48, 0xB8
    p[0] = 0x48;
    p[1] = 0xB8;
    *(uintptr_t*)(p + 2) = (uintptr_t)trampoline;

    // 2. jmp rax -> 0xFF, 0xE0
    p[10] = 0xFF;
    p[11] = 0xE0;

    // 3. Apply any requested padding with NOPs (0x90)
    for (int i = 0; i < pad; i++)
    {
        p[hookLength + i] = 0x90;
    }

    VirtualProtect(address, totalLength, oldProtect, &oldProtect);

    // Returns the gateway/next instruction address following the patched area
    return (void*)((uintptr_t)address + totalLength);
#else
    // 32-bit: the whole address space is reachable with a relative jmp,
    // which takes only 5 bytes:
    // jmp rel32 (E9 [4-byte offset from the end of this instruction])
    const size_t hookLength = 5;
    size_t totalLength = hookLength + pad;

    DWORD oldProtect;
    VirtualProtect(address, totalLength, PAGE_EXECUTE_READWRITE, &oldProtect);

    unsigned char* p = (unsigned char*)address;

    // 1. jmp rel32 -> 0xE9
    p[0] = 0xE9;
    *(int32_t*)(p + 1) = (int32_t)((uintptr_t)trampoline - ((uintptr_t)address + hookLength));

    // 2. Apply any requested padding with NOPs (0x90)
    for (int i = 0; i < pad; i++)
    {
        p[hookLength + i] = 0x90;
    }

    VirtualProtect(address, totalLength, oldProtect, &oldProtect);

    // Returns the gateway/next instruction address following the patched area
    return (void*)((uintptr_t)address + totalLength);
#endif
}

void Patch::WriteNoop(void* address, int length)
{
    DWORD oldProtect;
    VirtualProtect(address, length, PAGE_EXECUTE_READWRITE, &oldProtect);

    for (int i = 0; i < length; i++)
        ((unsigned char*)address)[i] = 0x90;

    VirtualProtect(address, length, oldProtect, &oldProtect);
}

void Patch::WriteString(void* address, const char* string)
{
    size_t len = strlen(string);
    DWORD oldProtect;

    VirtualProtect(address, len + 1, PAGE_EXECUTE_READWRITE, &oldProtect);

    // strcpy_s requires the destination buffer size (len + 1 includes the null terminator)
    strcpy_s((char*)address, len + 1, string);

    VirtualProtect(address, len + 1, oldProtect, &oldProtect);
}

void Patch::WriteBytes(void* address, void* data, int size)
{
    DWORD oldProtect;
    VirtualProtect(address, size, PAGE_EXECUTE_READWRITE, &oldProtect);

    memcpy(address, data, size);

    VirtualProtect(address, size, oldProtect, &oldProtect);
}

void Patch::ReadBytes(void* address, void* buffer, int size)
{
    // Reading general memory without explicitly modifying protections.
    // In strict 64-bit environments, guard pages will still throw exceptions, 
    // but standard executable/readable regions work fine.
    memcpy(buffer, address, size);
}

bool Patch::WriteFilePatch(const char* filename, size_t offset, void* data, size_t size)
{
    std::fstream f(filename, std::ios::in | std::ios::out | std::ios::binary);
    if (!f.is_open())
        return false;

    f.seekp(offset);
    f.write((char*)data, size);
    return f.good();
}

bool Patch::ReadFileBytes(const char* filename, size_t offset, void* buffer, size_t size)
{
    std::ifstream f(filename, std::ios::binary);
    if (!f.is_open())
        return false;

    f.seekg(offset);
    f.read((char*)buffer, size);
    return f.good();
}