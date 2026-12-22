#include "../Inc/RuntimeMemory.h"

void EnableMemLeakCheck(void)
{
    // macOS has no MSVC CRT leak checker; memory is managed by the C++ runtime.
}

void DumpMemoryLeaks(void)
{
}
