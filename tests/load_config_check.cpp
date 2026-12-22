#include "BootRom/flashtool_api.h"

#include <cstdio>
#include <fstream>

int main()
{
    int failures = 0;
    ExternalMemoryConfig config{};

    if (FlashTool_LoadConfigFile(&config, nullptr) != 0x3EA)
        failures++;
    if (FlashTool_LoadConfigFile(&config, "") != 0x3EA)
        failures++;
    if (FlashTool_LoadConfigFile(&config, "tests/does-not-exist.yaml") != 0x3EA)
        failures++;

    const char *good_path = "load_config_check.tmp.yaml";
    {
        std::ofstream out(good_path);
        out << "external_memory:\n  init_flow_version: 1\n";
    }
    if (FlashTool_LoadConfigFile(&config, good_path) != S_DONE)
        failures++;
    std::remove(good_path);

    const char *bad_path = "load_config_check_bad.tmp.yaml";
    {
        std::ofstream out(bad_path);
        out << "not_external_memory: {}\n";
    }
    if (FlashTool_LoadConfigFile(&config, bad_path) != 0x3EA)
        failures++;
    std::remove(bad_path);

    std::printf("load_config_check=%s\n", failures == 0 ? "PASS" : "FAIL");
    return failures == 0 ? 0 : 1;
}
