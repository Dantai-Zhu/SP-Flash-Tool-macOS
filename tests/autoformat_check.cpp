// Offline check that the real EMMCFormatArg / AutoFormatArg logic works with
// the partition information we reconstruct from a scatter file.
//
// No device or UI is required: the Connection is put into the same
// "DA connected" state the UI reaches after a successful DA handshake.

#include <QSharedPointer>
#include <cstdio>
#include <cstring>
#include <list>
#include <string>

#include "Conn/ConnImpl.h"
#include "Conn/ConnMedia.h"

// Connection keeps the DA connection state private.  We only need read/write
// access for this offline fixture; the class layout is unchanged.
#define private public
#include "Conn/Connection.h"
#undef private

#include "Arg/AutoFormatArg.h"
#include "Arg/EMMCFormatArg.h"
#include "CoreCompat/CoreCompatInternal.h"

static bool checkValue(const char *what, U64 got, U64 want)
{
    if (got == want) {
        std::printf("  %-42s = 0x%llX\n", what, (unsigned long long)got);
        return true;
    }
    std::printf("FAIL %s: got 0x%llX, want 0x%llX\n", what,
                (unsigned long long)got, (unsigned long long)want);
    return false;
}

int main()
{
    DL_HANDLE dl{};
    if (spft_scatter_load(&dl, "tests/sample-scatter/MT6768_test_scatter.txt") != 0) {
        std::printf("FAIL: could not load sample scatter\n");
        return 1;
    }

    FLASHTOOL_API_HANDLE_T handle = spft_create_handle_for_dl(&dl);
    if (!handle) {
        std::printf("FAIL: spft_create_handle_for_dl returned null\n");
        return 1;
    }
    if (DL_SetChecksumLevel(&dl, 3) != S_DONE || dl.checksum_level != 3) {
        std::printf("FAIL: DL_SetChecksumLevel did not retain level 3\n");
        return 1;
    }

    DA_REPORT_T report{};
    report.m_emmc_boot1_size = 0x400000;
    report.m_emmc_boot2_size = 0x400000;
    report.m_emmc_rpmb_size = 0x800000;
    report.m_emmc_ua_size = 0x40000000;
    report.m_emmc_gp1_size = 0x1000000;
    report.m_emmc_gp2_size = 0x2000000;
    report.m_emmc_gp3_size = 0x3000000;
    report.m_emmc_gp4_size = 0x4000000;
    const U64 total = report.m_emmc_boot1_size + report.m_emmc_boot2_size +
                      report.m_emmc_ua_size + report.m_emmc_rpmb_size +
                      report.m_emmc_gp1_size + report.m_emmc_gp2_size +
                      report.m_emmc_gp3_size + report.m_emmc_gp4_size;

    FlashTool_Connect_Arg connect_arg{};
    APCore::ConnArgBox *box =
        new APCore::ConnArgBox(0, nullptr, 0, HW_STORAGE_EMMC, connect_arg);
    box->SetFTHandle(handle);

    QSharedPointer<APCore::ConnArgBox> box_ptr(box);
    QSharedPointer<APCore::ConnMedia> media(new APCore::ConnMediaUART(""));
    APCore::Connection *conn = new APCore::Connection(media, box_ptr);
    conn->connected_ = 2;
    conn->p_inner_conn_ =
        QSharedPointer<APCore::ConnBase>(new APCore::DAConnection());
    static_cast<APCore::DAConnection *>(conn->p_inner_conn_.data())->Result() = report;

    // The real destructor calls Disconnect(); use a no-op deleter for this
    // synthetic (never USB-connected) Connection.
    QSharedPointer<APCore::Connection> cp(conn, [](APCore::Connection *) {});

    APCore::EMMCFormatArg arg(cp);
    U64 addr = 0xdeadbeef;
    U64 len = 0;
    arg.GenAutoFormatRange(cp, APCore::FormatSetting::Format_ALL, false, addr, len);
    bool ok = true;
    ok &= checkValue("Format_ALL address", addr, 0);
    ok &= checkValue("Format_ALL length", len, total);

    addr = 0xdeadbeef;
    len = 0;
    arg.GenAutoFormatRange(cp, APCore::FormatSetting::Format_Except_BL, false, addr, len);
    ok &= checkValue("Format_Except_BL address", addr, 0x40000);   // after PRELOADER
    ok &= checkValue("Format_Except_BL length", len, total - 0x40000);

    // If a DSP_BL partition is present, the old source subtracts its length
    // from the address after PRELOADER.  Exercise that second lookup through
    // the same offline partition-info path.
    DL_HANDLE dl_with_dsp = dl;
    ROM_INFO dsp{};
    std::strncpy(dsp.name, "DSP_BL", sizeof(dsp.name) - 1);
    dsp.begin_addr = 0x50000;
    dsp.end_addr = 0x5ffff;
    dsp.partition_size = 0x10000;
    dl_with_dsp.roms.push_back(dsp);

    FLASHTOOL_API_HANDLE_T dsp_handle = spft_create_handle_for_dl(&dl_with_dsp);
    box->SetFTHandle(dsp_handle);
    addr = 0xdeadbeef;
    len = 0;
    arg.GenAutoFormatRange(cp, APCore::FormatSetting::Format_Except_BL, false, addr, len);
    ok &= checkValue("Format_Except_BL + DSP_BL address", addr, 0x50000);
    ok &= checkValue("Format_Except_BL + DSP_BL length", len, total - 0x50000);
    spft_destroy_handle(dsp_handle);
    box->SetFTHandle(handle);

    spft_destroy_handle(handle);

    if (!ok) {
        std::printf("RESULT=FAIL\n");
        return 1;
    }
    std::printf("RESULT=PASS\n");
    return 0;
}
