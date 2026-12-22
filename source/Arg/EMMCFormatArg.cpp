#include "EMMCFormatArg.h"
#include "../Err/Exception.h"
#include "../Err/FlashToolErrorCodeDef.h"

namespace
{
U64 EmmcPartSize(const DA_REPORT_T *report, int part_id)
{
    switch (part_id)
    {
    case EMMC_PART_BOOT1: return report->m_emmc_boot1_size;
    case EMMC_PART_BOOT2: return report->m_emmc_boot2_size;
    case EMMC_PART_RPMB:  return report->m_emmc_rpmb_size;
    case EMMC_PART_GP1:   return report->m_emmc_gp1_size;
    case EMMC_PART_GP2:   return report->m_emmc_gp2_size;
    case EMMC_PART_GP3:   return report->m_emmc_gp3_size;
    case EMMC_PART_GP4:   return report->m_emmc_gp4_size;
    case EMMC_PART_USER:  return report->m_emmc_ua_size;
    default: return 0;
    }
}
}

APCore::EMMCFormatArg::EMMCFormatArg(const QSharedPointer<Connection> &conn, bool is_com_format,
                                     EMMC_Part_E id, bool is_auto_fmt):
    format_all_length_(0),
    is_combo_fmt_(is_com_format),
    is_auto_fmt_(is_auto_fmt),
    part_id_(id)
{
    this->CalcFormatAllLength(& conn->da_report());
}

void APCore::EMMCFormatArg::GenAutoFormatRange(const QSharedPointer<Connection> &conn,
                        const FormatSetting::AutoFormatFlag fmt_flag,
                        bool does_physical_format,
                        U64 &fmt_addr,
                        U64 &fmt_len)
{
    LOG("physical(%d)", does_physical_format);

    switch(fmt_flag)
    {
    case FormatSetting::Format_ALL:
    {
        fmt_addr = 0;
        fmt_len = this->format_all_length_;

        LOG("Format_ALL(0x%llx, 0x%llx)", fmt_addr, fmt_len);
    }
    break;

    case FormatSetting::Format_Except_BL:
    {
        unsigned int bl_addr = 0;
        unsigned int bl_len  = 0;
        unsigned int dsp_bl_addr = 0;
        unsigned int dsp_bl_len = 0;

        if(!AutoFormatArg::QueryPartLayout(conn, "PRELOADER", bl_addr, bl_len))
        {
            THROW_APP_EXCEPTION(FT_FIND_NVRAM_ERROR, "");
        }

        fmt_addr = bl_addr + bl_len;

        if(AutoFormatArg::QueryPartLayout(conn, "DSP_BL", dsp_bl_addr, dsp_bl_len))
            fmt_addr += dsp_bl_len;

        fmt_len = this->format_all_length_ - fmt_addr;
    }
    break;

    default:
        Q_ASSERT(0 && "Unknown auto format flag.");
    }
}

void  APCore::EMMCFormatArg::CalcFormatAllLength(const DA_REPORT_T* da_report)
{
    if(is_combo_fmt_)
    {
        if(is_auto_fmt_)
        {
            com_fmt_range range;
            range.fmt_begin = 0;
            range.fmt_length = 0;
            range.is_bl_range = false;

            for(int i = EMMC_PART_BOOT1; i <= EMMC_PART_USER; i++)
            {
                // 5.2404's EMMCFormatArg::CalcFormatAllLength skips RPMB
                // (part 3) and any partition whose reported size is 0.
                // 5.1720 pushed both RPMB and the 0-sized GP areas, so the
                // third format command targeted RPMB and the DA rejected it.
                if(i == EMMC_PART_RPMB)
                    continue;

                U64 length = EmmcPartSize(da_report, i);
                if(length == 0)
                    continue;

                range.part_id = i;
                range.fmt_length = length;
                range.is_bl_range = (i == EMMC_PART_BOOT1 ||
                                     i == EMMC_PART_BOOT2);

                if(i == part_id_)
                    this->format_all_length_ = range.fmt_length;

                fmt_range_list_.push_back(range);
            }
        }
        else if(part_id_ > EMMC_PART_UNKNOWN && part_id_ < EMMC_PART_END)
        {
            switch(part_id_)
            {
            case EMMC_PART_BOOT1:
                this->format_all_length_ = da_report->m_emmc_boot1_size;
                break;

            case EMMC_PART_BOOT2:
                this->format_all_length_ = da_report->m_emmc_boot2_size;
                break;

            case EMMC_PART_RPMB:
                this->format_all_length_ = da_report->m_emmc_rpmb_size;
                break;

            case EMMC_PART_USER:
                this->format_all_length_ = da_report->m_emmc_ua_size;
                break;
            default:
                break;
            }
        }
    }    
    else
        this->format_all_length_ = da_report->m_emmc_boot1_size +
            da_report->m_emmc_boot2_size + da_report->m_emmc_ua_size + da_report->m_emmc_rpmb_size +
            da_report->m_emmc_gp1_size + da_report->m_emmc_gp2_size + da_report->m_emmc_gp3_size +
            da_report->m_emmc_gp4_size;

}

