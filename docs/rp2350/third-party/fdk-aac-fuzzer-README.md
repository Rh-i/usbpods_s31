# libFraunhoferAAC 解码器 Fuzzer

> 本文是 fdk-aac fuzzer README 的简体中文译文。英文原版已按整理要求删除；许可证见 [../../3rd-party/fdk-aac/NOTICE](../../3rd-party/fdk-aac/NOTICE)。

## 插件设计考量

AAC 解码器的 fuzzer 插件基于对编解码器的理解而设计，力求达到以下目标：

##### 最大化代码覆盖率

该 fuzzer 使用以下配置参数：

1. 传输类型（参数名：`TRANSPORT_TYPE`）

| 参数 | 有效值 | 配置值 |
|------------- |-------------| ----- |
| `TRANSPORT_TYPE` | 0.`TT_UNKNOWN` 1.`TT_MP4_RAW` 2.`TT_MP4_ADIF` 3.`TT_MP4_ADTS` 4.`TT_MP4_LATM_MCP1` 5.`TT_MP4_LATM_MCP0` 6.`TT_MP4_LOAS` 7.`TT_DRM` | `TT_MP4_ADIF` |

注意：`TRANSPORT_TYPE` 可设为上述任意值。在 fuzzer 插件中它被设为 `TT_MP4_ADIF`。

##### 最大化输入数据利用率

插件通过循环将全部输入数据喂给编解码器。

 * 若解码操作成功，则按由有效字节数计算出的偏移量前移输入。
 * 若解码操作失败，则每次前移 1 字节，直到到达有效帧或码流末尾。

这样可确保插件能容忍任意类型的输入（空、超大、畸形等），不会因任何输入调用 `exit()`，从而提高发现漏洞的概率。

## 构建

本节说明构建 `aac_dec_fuzzer` 二进制文件的步骤。

## Android

### 构建步骤

构建 fuzzer：

```
  $ mm -j$(nproc) aac_dec_fuzzer
```

### 运行步骤

创建目录 `CORPUS_DIR`，并将一些 AAC 文件拷贝到该文件夹。将该目录推送到设备。

在设备上运行：

```
  $ adb sync data
  $ adb shell /data/fuzz/arm64/aac_dec_fuzzer/aac_dec_fuzzer CORPUS_DIR
```

在主机上运行：

```
  $ $ANDROID_HOST_OUT/fuzz/x86_64/aac_dec_fuzzer/aac_dec_fuzzer CORPUS_DIR
```

# libFraunhoferAAC 编码器 Fuzzer

## 插件设计考量

编码器的 fuzzer 插件基于对编解码器的理解而设计，力求达到以下目标：

##### 最大化代码覆盖率

配置参数并非硬编码，而是根据输入数据选择。这样可确保 fuzzer 覆盖更多代码路径。

以下参数被传给 `aacEncoder_SetParam`，以设置对应的 `AACENC_PARAM` 参数：

| AACENC_PARAM 参数 | 有效值 | 配置值 |
|-------------| ----- |----- |
|`AACENC_SBR_MODE` | `-1` `0` `1` `2` | 由数据第 1 个字节计算得出 |
|`AACENC_AOT` |`AOT_NONE` `AOT_NULL_OBJECT` `AOT_AAC_MAIN` `AOT_AAC_LC` `AOT_AAC_SSR` `AOT_AAC_LTP` `AOT_SBR` `AOT_AAC_SCAL` `AOT_TWIN_VQ` `AOT_CELP` `AOT_HVXC` `AOT_RSVD_10` `AOT_RSVD_11` `AOT_TTSI` `AOT_MAIN_SYNTH` `AOT_WAV_TAB_SYNTH` `AOT_GEN_MIDI` `AOT_ALG_SYNTH_AUD_FX` `AOT_ER_AAC_LC` `AOT_RSVD_18` `AOT_ER_AAC_LTP` `AOT_ER_AAC_SCAL` `AOT_ER_TWIN_VQ` `AOT_ER_BSAC` `AOT_ER_AAC_LD` `AOT_ER_CELP` `AOT_ER_HVXC` `AOT_ER_HILN` `AOT_ER_PARA` `AOT_RSVD_28` `AOT_PS` `AOT_MPEGS` `AOT_ESCAPE` `AOT_MP3ONMP4_L1` `AOT_MP3ONMP4_L2` `AOT_MP3ONMP4_L3` `AOT_RSVD_35` `AOT_RSVD_36` `AOT_AAC_SLS` `AOT_SLS` `AOT_ER_AAC_ELD` `AOT_USAC` `AOT_SAOC` `AOT_LD_MPEGS` `AOT_MP2_AAC_LC` `AOT_MP2_SBR` `AOT_DRM_AAC` `AOT_DRM_SBR` `AOT_DRM_MPEG_PS` `AOT_DRM_SURROUND` `AOT_DRM_USAC` | 由数据第 2 个字节计算得出 |
|`AACENC_SAMPLERATE` | `8000` `11025` `12000` `16000` `22050` `24000` `32000` `44100` `48000` `64000` `88200` `96000` | 由数据第 3 个字节计算得出 |
|`AACENC_BITRATE` | 范围 `8000` 到 `960000` | 由数据第 4、5、6 个字节计算得出 |
|`AACENC_CHANNELMODE` | `MODE_1` `MODE_2` `MODE_1_2` `MODE_1_2_1` `MODE_1_2_2` `MODE_1_2_2_1` `MODE_1_2_2_2_1` `MODE_6_1` `MODE_7_1_BACK` `MODE_7_1_TOP_FRONT` `MODE_7_1_REAR_SURROUND` `MODE_7_1_FRONT_CENTER` `MODE_212` | 由数据第 7 个字节计算得出 |
|`AACENC_TRANSMUX` | `TT_MP4_RAW` `TT_MP4_ADIF` `TT_MP4_ADTS` `TT_MP4_LATM_MCP1` `TT_MP4_LATM_MCP0` `TT_MP4_LOAS` `TT_DRM` | 由数据第 8 个字节计算得出 |
|`AACENC_SBR_RATIO` | `-1` `0` `1` `2` | 由数据第 9 个字节计算得出 |
|`AACENC_BITRATEMODE` |`AACENC_BR_MODE_INVALID` `AACENC_BR_MODE_CBR` `AACENC_BR_MODE_VBR_1` `AACENC_BR_MODE_VBR_2` `AACENC_BR_MODE_VBR_3` `AACENC_BR_MODE_VBR_4` `AACENC_BR_MODE_VBR_5` `AACENC_BR_MODE_FF` `AACENC_BR_MODE_SFR` | 由数据第 34 个字节计算得出 |
|`AACENC_GRANULE_LENGTH` |`120` `128` `240` `256` `480` `512` `1024` | 由数据第 35 个字节计算得出 |
|`AACENC_CHANNELORDER` |`CH_ORDER_MPEG` `CH_ORDER_WAV` | 由数据第 36 个字节计算得出 |
|`AACENC_AFTERBURNER` |`0` `1` | 由数据第 37 个字节计算得出 |
|`AACENC_BANDWIDTH` |`0` `1` | 由数据第 38 个字节计算得出 |
|`AACENC_IDX_PEAK_BITRATE` | 范围 `8000` 到 `960000` | 由数据第 39 个字节计算得出 |
|`AACENC_HEADER_PERIOD` | 范围 `0` 到 `255` | 由数据第 40 个字节计算得出 |
|`AACENC_SIGNALING_MODE` |`-1` `0` `1` `2` `3` | 由数据第 41 个字节计算得出 |
|`AACENC_TPSUBFRAMES` | 范围 `0` 到 `255` | 由数据第 42 个字节计算得出 |
|`AACENC_AUDIOMUXVER` |`-1` `0` `1` `2` | 由数据第 43 个字节计算得出 |
|`AACENC_PROTECTION` |`0` `1` | 由数据第 44 个字节计算得出 |
|`AACENC_ANCILLARY_BITRATE` | 范围 `0` 到 `960000` | 由数据第 45 个字节计算得出 |
|`AACENC_METADATA_MODE` |`0` `1` `2` `3` | 由数据第 46 个字节计算得出 |

以下值用于配置由类变量 `mMetaData` 表示的元数据：

| 变量名 | 可能的值 | 配置值 |
|------------- | ----- |----- |
| `drc_profile`   | `AACENC_METADATA_DRC_NONE` `AACENC_METADATA_DRC_FILMSTANDARD` `AACENC_METADATA_DRC_FILMLIGHT` `AACENC_METADATA_DRC_MUSICSTANDARD` `AACENC_METADATA_DRC_MUSICLIGHT` `AACENC_METADATA_DRC_SPEECH` `AACENC_METADATA_DRC_NOT_PRESENT` | 由数据第 10 个字节计算得出 |
| `comp_profile`   | `AACENC_METADATA_DRC_NONE` `AACENC_METADATA_DRC_FILMSTANDARD` `AACENC_METADATA_DRC_FILMLIGHT` `AACENC_METADATA_DRC_MUSICSTANDARD` `AACENC_METADATA_DRC_MUSICLIGHT` `AACENC_METADATA_DRC_SPEECH` `AACENC_METADATA_DRC_NOT_PRESENT` | 由数据第 11 个字节计算得出 |
| `drc_TargetRefLevel`   | 范围 `0` 到 `255` | 由数据第 12 个字节计算得出 |
| `comp_TargetRefLevel`   | 范围 `0` 到 `255` | 由数据第 13 个字节计算得出 |
| `prog_ref_level_present`   | `0` `1` | 由数据第 14 个字节计算得出 |
| `prog_ref_level`   | 范围 `0` 到 `255` | 由数据第 15 个字节计算得出 |
| `PCE_mixdown_idx_present`   | `0` `1` | 由数据第 16 个字节计算得出 |
| `ETSI_DmxLvl_present`   | `0` `1` | 由数据第 17 个字节计算得出 |
| `centerMixLevel`   | 范围 `0` 到 `7` | 由数据第 18 个字节计算得出 |
| `surroundMixLevel`   | 范围 `0` 到 `7` | 由数据第 19 个字节计算得出 |
| `dolbySurroundMode`   | 范围 `0` 到 `2` | 由数据第 20 个字节计算得出 |
| `drcPresentationMode`   | 范围 `0` 到 `2` | 由数据第 21 个字节计算得出 |
| `extAncDataEnable`   | `0` `1` | 由数据第 22 个字节计算得出 |
| `extDownmixLevelEnable`   | `0` `1` | 由数据第 23 个字节计算得出 |
| `extDownmixLevel_A`   | 范围 `0` 到 `7` | 由数据第 24 个字节计算得出 |
| `extDownmixLevel_B`   | 范围 `0` 到 `7` | 由数据第 25 个字节计算得出 |
| `dmxGainEnable`   | `0` `1` | 由数据第 26 个字节计算得出 |
| `dmxGain5`   | 范围 `0` 到 `255` | 由数据第 27 个字节计算得出 |
| `dmxGain2`   | 范围 `0` 到 `255` | 由数据第 28 个字节计算得出 |
| `lfeDmxEnable`   | `0` `1` | 由数据第 29 个字节计算得出 |
| `lfeDmxLevel`   | 范围 `0` 到 `15` | 由数据第 30 个字节计算得出 |

索引 `mInBufferIdx_1`、`mInBufferIdx_2` 和 `mInBufferIdx_3`（范围 0 到 2）分别由数据第 31、32、33 个字节计算得出。

##### 最大化输入数据利用率

插件将全部输入数据喂给编解码器，并且即使编码失败也继续执行。这样可确保插件能容忍任意类型的输入（空、超大、畸形等），不会因任何输入调用 `exit()`，从而提高发现漏洞的概率。

## 构建

本节说明构建 `aac_enc_fuzzer` 二进制文件的步骤。

## Android

### 构建步骤

构建 fuzzer：

```
  $ mm -j$(nproc) aac_enc_fuzzer
```

### 运行步骤

创建目录 `CORPUS_DIR`，并将一些裸数据文件拷贝到该文件夹。将该目录推送到设备。

在设备上运行：

```
  $ adb sync data
  $ adb shell /data/fuzz/arm64/aac_enc_fuzzer/aac_enc_fuzzer CORPUS_DIR
```

在主机上运行：

```
  $ $ANDROID_HOST_OUT/fuzz/x86_64/aac_enc_fuzzer/aac_enc_fuzzer CORPUS_DIR
```

## 参考资料

 * http://llvm.org/docs/LibFuzzer.html
 * https://github.com/google/oss-fuzz
