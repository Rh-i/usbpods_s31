/*
 * codec_registry.c — THE codec list. Priority order: selection walks this
 * top-down and takes the first available codec the remote accepts.
 * 新增 codec 还要同步 CMake 源列表和 HAVE_* 宏。
 */
#include <stddef.h>
#include "codec.h"
#include "service/mode/bt_core_mode.h"
#include "service/settings/settings.h"

/* 优先级：LDAC > LHDC > AAC-LC > SBC。耳机不通告高码率编码时自动回退。 */
const codec_ops_t * const codec_registry[] = {
#ifdef HAVE_LDAC
    &codec_ldac_ops,
#endif
#ifdef HAVE_LHDC
    &codec_lhdc_ops,
#endif
#ifdef HAVE_AACELD
    &codec_aaceld_ops,
#endif
#ifdef HAVE_AAC_FDK
    &codec_aac_ops,
#endif
    &codec_sbc_ops,
    NULL,
};

const codec_ops_t *codec_by_id(uint8_t id){
    for (int i = 0; codec_registry[i]; i++)
        if (codec_registry[i]->id == id) return codec_registry[i];
    return NULL;
}

/* User toggle (settings()->codec_dis, bit 1<<id = disabled): selection skips
   disabled codecs at the NEXT connection. SBC is the mandatory A2DP baseline
   and always reports enabled, so a headset can never be left codec-less. */
bool codec_enabled(uint8_t id){
    if (bt_core_mode_is_high(bt_core_mode_load()))
    {
        return id == CODEC_ID_LHDC;
    }
    if (id == CODEC_ID_SBC) return true;
    return (settings()->codec_dis & (uint8_t)(1u << id)) == 0;
}
