#include "BootRom/flashtool_api.h"

#include <cstdint>
#include <cstdio>

int main()
{
    int failures = 0;

    // Invalid arguments: v1 returns S_INVALID_ARGUMENTS (0x3EA).
    FLASHTOOL_API_HANDLE_T handle = nullptr;
    FlashTool_Connect_Arg arg{};
    int stop = 0;
    if (FlashTool_Setup_API_Handle("invalid", nullptr, &handle, &stop) != 0x3EA)
        failures++;
    if (FlashTool_Setup_API_Handle("invalid", &arg, nullptr, &stop) != 0x3EA)
        failures++;

    // v1 retains p_arg->m_p_dl_handle and p_stopflag.  FlashTool_IsToStop
    // observes the same AP_STOP sentinel used by the UI.
    DL_HANDLE_T fake_dl = (DL_HANDLE_T)(uintptr_t)0x1234;
    arg.m_p_dl_handle = fake_dl;
    int rc = FlashTool_Setup_API_Handle("adapter-name", &arg, &handle, &stop);
    if (rc != S_DONE || !handle)
        failures++;
    DL_HANDLE_T got_dl = nullptr;
    if (rc == S_DONE && handle &&
        (FlashTool_GetDLHandle(handle, &got_dl) != S_DONE || got_dl != fake_dl))
        failures++;
    stop = 0x2694;
    if (rc == S_DONE && !FlashTool_IsToStop(handle))
        failures++;
    stop = 0;
    if (rc == S_DONE && FlashTool_IsToStop(handle))
        failures++;
    if (rc == S_DONE)
        FlashTool_Disconnect(&handle);
    if (handle != nullptr)
        failures++;

    printf("setup_api_handle_check=%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
