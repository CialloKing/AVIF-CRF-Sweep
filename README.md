# AVIF-CRF-Sweep

**一键评估 AVIF 编码质量**
在指定 CRF 范围内自动编码图像，计算 VMAF、SSIM、XPSNR、SSIMULACRA2、Butteraugli 等客观指标，并生成 CSV 报告。

## 依赖

需在系统 PATH 或程序同目录下提供：
- `ffmpeg`、`ffprobe`
- `ssimulacra2.exe`
- `butteraugli_main.exe`



## 快速开始

1. 将测试图像放入 `./input` 文件夹（或通过 `-i` 指定）。
2. 运行扫描：

```bash
# 扫描 CRF 20–40，输出到 ./output
AVIF-CRF-Sweep --crf-min 20 --crf-max 40

# 仅测试 CRF 30
AVIF-CRF-Sweep --crf 30

# 显示详细日志
AVIF-CRF-Sweep -v
```

3. 查看结果：
- `output/report.csv` – 各项指标
- `output/*.avif` – 各 CRF 对应的编码图像

## 常用参数

| 参数 | 说明 | 默认值 |
|------|------|--------|
| `-i <path>` | 输入图像 | `./input` 首文件 |
| `-o <dir>` | 输出目录 | `./output` |
| `--encoder <name>` | 编码器 | `libaom-av1` |
| `--pix-fmt <fmt>` | 像素格式 | `yuv444p` |
| `--cpu-used <n>` | 速度 | `2` |
| `--threads <n>` | 线程数 | `0`(自动) |
| `--crf-min/max` | CRF 范围 | `0`–`63` |
| `--crf <val>` | 单一 CRF | 范围扫描 |
| `--no-xpsnr` | 跳过 XPSNR | 计算 |

完整参数源码查看。

## 输出指标

| 指标 | 说明 | 倾向 |
|------|------|------|
| VMAF | Netflix VMAF | ↑ |
| SSIM / MS-SSIM | 结构相似度 | ↑ |
| PSNR-Y | 亮度 PSNR | ↑ |
| XPSNR / W‑XPSNR | 加权 XPSNR | ↑ |
| SSIMULACRA2 | 感知质量（可为负数） | ↑ |
| Butteraugli | 感知失真（3-norm） | ↓ |
| Size(B) | 文件大小 | – |
| Time(ms) | 编码耗时 | – |

无效值显示 `N/A`。

## 注意事项

- 支持任意输入格式（PNG、JPEG、WebP 等），程序会自动转换为 PNG 供外部工具使用。
- 运行结束后临时文件自动清理。

## License

GPL3.0
