# AirPods Pro 2 48k/16 实测

日期：2026-12-08

测试条件：

- 固件：normal 模式
- 耳机：AirPods Pro 2
- 槽位：1
- USB：48000 Hz / 16 bit / 2 ch
- 音频源持续播放
- TX 功率：18 dBm
- 音量：40%
- 未重新烧录，只通过槽位配置、断开、重新连接切换编码

切换顺序：

```text
slotcfg 1 codec ...
disconnect
connect 1
```

## 结果

| 编码    | 实际格式 | 流 kbps | CPU0 |    CPU1 |   包率 | push_drops | send_fails |
| ------- | -------- | ------- | ---: | ------: | -----: | ---------: | ---------: |
| AAC-ELD | 48k/16   | 256     |   2% | 62–71% | 36.6/s |          0 |          0 |
| AAC-LC  | 48k/16   | 240     |   2% |     39% | 51.6/s |          0 |          0 |
| SBC     | 48k/16   | 未统计  |   2% |      5% | 55.0/s |          0 |          0 |

## 任务占用

AAC-ELD：

```text
eld_enc   core=1  cpu≈55%
btstack   core=1  cpu≈6%
btdm      core=1  cpu≈7%
```

AAC-LC：

```text
aac_enc   core=1  cpu≈35%
btstack   core=1  cpu≈7%
btdm      core=1  cpu≈8%
```

SBC：

```text
sbc_enc   core=1  cpu≈7%
btstack   core=1  cpu≈4%
btdm      core=1  cpu≈7%
```

## 说明

normal 模式下 Controller、BTstack 和编码器都在 CPU1，CPU0 只运行 USB、控制台和业务，因此 CPU0 始终约 2%。

AAC-ELD 使用 3 AU/包，约 36.6 包/s；AAC-LC 一包一个 LATM AU；SBC 最多 8 帧/包。

ELD 的 CPU 占用明显高于 AAC-LC 和 SBC，原因是 FDK AAC-ELD AOT 39、VBR 编码和 3 AU 打包的计算量更高。

当前 normal 模式不启用 LHDC。LHDC 需要 `btmode lhdc` 并软重启。
