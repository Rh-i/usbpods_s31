# 基准测试

> 本文是 fdk-aac AacEncBenchmark README 的简体中文译文。英文原版已按整理要求删除；许可证见 [../../3rd-party/fdk-aac/NOTICE](../../3rd-party/fdk-aac/NOTICE)。

该基准测试应用统计 AAC 编码器处理给定输入集所花费的时间，用于在 Android 设备上对编码器模块进行基准测试。

本文档说明如何运行 AAC 编码器基准测试。

按以下步骤构建测试套件：

```
mmm external/aac/tests/AacEncBenchmark/
```

# 资源

测试资源文件夹取自[此处](https://dl.google.com/android-unittest/media/external/aac/tests/AacEncBenchmark/AacEncBenchmark-1.0.zip)。

下载 AacEncBenchmark-1.0.zip，解压后推送到设备上的任意路径，例如 `/sdcard/test`。你也可以选用自己指定的其他路径。

```
unzip AacEncBenchmark-1.0.zip
adb push AacEncBenchmark-1.0 /sdcard/test
```

# <a name="BenchmarkApplication"></a> 基准测试应用

要运行测试套件以测量性能，请按以下步骤操作：

基准测试应用有两种运行方式。

## 使用 atest 运行

注意：atest 命令会安装基准测试应用，并将所需的测试文件推送到设备。

运行基准测试，请执行以下命令：

```
atest AacEncBenchmark
```

## 不使用 atest 运行（推送二进制到设备并运行）

要运行测试套件以测量编码器性能，请按以下步骤操作：

64 位二进制文件将生成在以下路径：`${OUT}/data/benchmarktest64/AacEncBenchmark/`

32 位二进制文件将生成在以下路径：`${OUT}/data/benchmarktest/AacEncBenchmark/`

要测试 64 位二进制，请从 `benchmarktest64` 推送二进制文件。

```
adb push $(OUT)/data/benchmarktest64/AacEncBenchmark/AacEncBenchmark /data/local/tmp/
```

要测试 32 位二进制，请从 `benchmarktest` 推送二进制文件。

```
adb push $(OUT)/data/benchmarktest/AacEncBenchmark/AacEncBenchmark /data/local/tmp/
```

测试资源文件的获取方法见[资源](#资源)一节。

完成上述步骤后，`/sdcard/test` 下应包含 `AacEncBenchmark-1.0` 文件夹，`/data/local/tmp` 下应包含待执行的基准测试二进制。

运行以下命令查看基准测试结果：

```
adb shell
cd /data/local/tmp/
chmod a+x AacEncBenchmark
./AacEncBenchmark
```

运行以下命令生成 CSV 报告并查看基准测试结果：

```
adb shell
cd /data/local/tmp/
chmod a+x AacEncBenchmark
./AacEncBenchmark --benchmark_out=output.csv
```

如果资源文件推送的目标文件夹路径不是 `/sdcard/test/`，请按下例将实际文件夹路径作为参数传入，并运行以下命令查看基准测试结果。这里假设路径为 `/sdcard/test/AacEncBenchmark-1.0`：

```
adb shell
cd /data/local/tmp/
chmod a+x AacEncBenchmark
./AacEncBenchmark --path=/sdcard/test/AacEncBenchmark-1.0
```

运行以下命令将基准测试结果保存到 `output.csv`，该文件会生成在设备上的同一路径下。

你可以将输出 CSV 文件名改为任意名称，并生成到任意指定的绝对路径。

```
adb shell
cd /data/local/tmp/
chmod a+x AacEncBenchmark
./AacEncBenchmark --path=/sdcard/test/AacEncBenchmark-1.0/ --benchmark_out=output.csv
```

# 结果分析

如选择输出，基准测试结果会保存在 CSV 文件中，可用于分析。

注意：该时间戳以纳秒为单位，并会随当前系统时间变化。

可使用 `adb pull` 命令从设备拉取该 CSV 文件。

```
adb pull /data/local/tmp/output.csv ./output.csv
```

## CSV 列

CSV 中包含以下列。

注意：所有时间值均以纳秒为单位。

1. **fileName**：用作基准测试输入的文件。

2. **Channels**：输入音频码流包含的声道数。

3. **SampleRate**：输入音频码流的采样率。

4. **bitRate**：输入音频码流的码率。

5. **profile**：输入音频码流的 profile。

6. **real_time**：进程从开始到结束的总耗时，包含等待与延迟时间。

7. **cpu_time**：CPU 为进程主动执行指令所花费的总时间。
