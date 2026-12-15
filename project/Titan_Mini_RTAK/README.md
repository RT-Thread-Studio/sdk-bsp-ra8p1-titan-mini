# Titan Mini RA8P1 · RT-AK 快速上手

## 直接导入 SDK 工程

在 RT-Thread Studio 中选「文件 → 导入 → 常规 → 现有项目到工作空间」，选择 `project/Titan_Mini_RTAK`，保留工程在 SDK 中的原位置。也可以通过 Titan Board Mini 1.3.0 的示例列表新建 `Titan_Mini_RTAK`，所需源码将复制到工程内。

使用新版 Env（Python 3）、Arm GNU 13.3 和 J-Link，构建 Debug 后下载 `Debug/rtthread.hex`。原始模板不含模型，可通过 `USB_DEV` 串口（115200，8N1）执行 `usb_msc status` 验证启动，默认不生成 `rtak-model.bin`。

## 使用模型

下面用 **RT-AK Studio 0.8.9** 和本版 SDK 生成一个独立的关键词识别工程。每个内置模型随附 11 个测试文件，准备一张 FAT/FAT32 卡即可测试。请把 SDK 和输出目录分别放在较短、无空格的路径下。

## 1. 选模型

打开 `rt-ak-studio.exe`，首次使用按提示初始化。在[模型工作台](docs/studio/models.jpeg)点「从模型库选择」→「DS-CNN KWS」→「选择交付方式」。换成 MNIST、CIFAR-10 或 VWW 时，先用默认校准数据完成量化。

## 2. 生成工程

① 选「完整示例工程」 → ② 勾选 Titan Mini RA8P1 → ③ 选择 `sdk-bsp-ra8p1-titan-mini` 根目录 → ④ 在 SDK 外选一个保存目录 → ⑤ 点「生成示例工程」。

![Titan Mini RA8P1 完整工程生成步骤](docs/studio/project.svg)

第一次生成的关键词工程保存在 `audio/kws_titan_project_001/`。点「打开示例工程」，在 RT-Thread Studio 中导入 `projects/titan_mini_ra8p1/`，构建 Debug，通过 J-Link 下载 `Debug/rtthread.hex`。HEX 仅包含 CM85 应用，带 SD 模型段的 ELF 用于符号调试，请勿直接下载。也可在配置好 Arm GNU 的 RT-Thread Env 中运行 `scons -j6`，命令行构建产物在工程根目录。

<details>
<summary>已有工程，怎么单独导出运行库？</summary>

① 选「独立运行库」 → ② 选 Titan Mini RA8P1 → ③ 选保存目录 → ④ 点「导出运行库」。在模板副本中，按 `rt_ak_lib/README.md` 接入 `example/` 里的示例，记得使用示例的 `applications/SConscript` 并保留本工程的 `applications/model_sd.c`。

![Titan Mini RA8P1 独立运行库导出步骤](docs/studio/library.svg)

</details>

## 3. 测试文件

1. 连接 `USB_DEV`，在 Windows 的 Titan 盘符下复制工程里的 `sdcard/rtak` 文件夹和同次构建的 `Debug/rtak-model.bin`，两者都放在卡根目录。
2. 等文件复制完成，再用串口（115200，8N1）执行下方命令。无需手动弹出磁盘。

```sh
rtak file rtak/input/audio/kws
```

3. 等 `msh />` 返回后刷新磁盘，按串口 `output=` 查看结果。首轮示例为 `rtak/results/audio/kws_titan_001/yes.json`，预期 `label=Yes`。

请勿在推理期间从电脑写卡。板端访问 SD 卡时会短暂停止 USB 文件传输，写完并同步后自动恢复。遇到 `SD busy`，等电脑停止读写后重试。若在 Windows 主动弹出磁盘，可用 `usb_msc on` 重新显示盘符。出现同步错误时请先检查 SD 卡。

`usb_msc status` 显示 `mode=auto` 表示当前固件支持自动切换。旧固件需用本版 SDK 重新生成、构建并下载。

## 换自己的文件

每个工程运行一个模型。先用 `rtak status` 确认模型和 `input_dir`，再执行 `rtak file <文件或目录> [-o 输出目录]`。指定目录时，只处理该层中扩展名匹配的文件。更换目录不会切换模型。

只测一条录音时，指定文件路径。要把整批结果写到卡上的 `my_results/`，用 `-o` 指定父目录，程序会在其中新建带编号的结果目录。

```sh
rtak file rtak/input/audio/kws/yes.wav
rtak file rtak/input/audio/kws -o my_results
```

上面的路径都从 SD 卡根目录算起。只写文件名时，例如 `rtak file yes.wav`，程序会到 `input_dir` 中查找。

| 当前模型 | SD 卡输入目录 | 文件 | 结果 |
| --- | --- | --- | --- |
| MNIST | `rtak/input/images/mnist/` | 黑底白字 BMP | 数字 0–9 |
| CIFAR-10 | `rtak/input/images/cifar10/` | 彩色 BMP | 物体类别 |
| VWW | `rtak/input/images/vww/` | 彩色 BMP | 是否有人 |
| YOLOv8n | `rtak/input/images/yolov8n/` | 彩色 BMP | 检测框、类别、分数 |
| DS-CNN KWS | `rtak/input/audio/kws/` | 单声道 WAV | 英文关键词 |
| ToyCar AD01 | `rtak/input/audio/toycar/` | 单声道 WAV | 重建误差 |
| 自定义目标检测 | `rtak/input/images/<短名>_<哈希前8位>/` | 彩色 BMP | 检测框、类别、分数 |
| 自定义 INT8 张量 | `rtak/input/tensors/<短名>_<哈希前8位>/` | 原始 BIN | 输出数据摘要 |

图片用 24 位无压缩 BMP。录音用 16 kHz 单声道 PCM16 WAV，至少 1 秒，取前 1 秒。YOLOv8n 还支持 `rtak camera start`、`rtak camera status` 和 `rtak camera stop`。

自定义模型的目录名包含 INT8 模型 SHA-256 的前 8 位，请直接使用 `rtak status` 显示的路径。旧卡上的文件可以按模型分到上表目录，也可以指定原文件路径单独测试。目录不存在或没有匹配的文件时，命令会报错退出，不会改扫上级目录。
