#include <iostream>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
#include <cmath>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <thread>
#include <regex>
#include <iomanip>
#include <limits>
#include <stdexcept>

// nlohmann/json
#include "json.hpp"
using json = nlohmann::json;

namespace fs = std::filesystem;

#ifdef _WIN32
#define NOMINMAX          // 防止 min/max 宏污染
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#define popen _popen
#define pclose _pclose
#endif



// ===================================================================
//  AVIF 图像质量评估命令行工具 (AVIF-CRF-Sweep)
// ===================================================================
//  功能：
//    对输入的静态图像进行 AV1 编码（输出 AVIF 格式），在给定的 CRF
//    范围内逐个测试，并计算多种客观质量指标：SSIM, PSNR‑Y, MS‑SSIM,
//    VMAF, XPSNR (以及加权 W‑XPSNR), SSIMULACRA2, Butteraugli，
//    最终将所有结果汇总到 CSV 报告中。
//
//  外部依赖（需提前安装并加入 PATH，或放在程序同目录下）：
//    - ffmpeg   ：用于编码、解码和多数指标计算
//    - ffprobe  ：获取源图像分辨率、位深等元信息
//    - ssimulacra2.exe      ：计算 SSIMULACRA2 指标
//    - butteraugli_main.exe ：计算 Butteraugli 感知失真
//
//  用法：
//    AVIF-CRF-Sweep [选项]
//
//  主要选项：
//    -i, --input <path>    输入图像文件路径（必填，或程序会在 ./input
//                          目录下自动寻找第一个文件）
//    -o, --output-dir <dir>输出目录，默认 ./output
//    --encoder <name>      使用的编码器，默认 libaom-av1
//    --pix-fmt <fmt>       像素格式，默认 yuv444p
//    --crf <value>         指定单一 CRF 值进行测试（范围 0‑63）
//    --crf-min <value>     CRF 范围起点，默认 0
//    --crf-max <value>     CRF 范围终点，默认 63
//    --cpu-used <n>        编码速度（libaom），默认 2
//    --tile-cols <n>       分片列数（-1 表示自动），默认 -1
//    --row-mt <n>          行级多线程（0/1），默认 1
//    --threads <n>         线程数（0 表示自动），默认 0
//    --aom-params <str>    libaom 额外参数（将覆盖默认优化参数）
//    --no-default-aom      禁用内置的 libaom 优化参数
//    --svt-preset <n>      SVT‑AV1 预设（默认 0）
//    --svt-params <str>    SVT‑AV1 额外参数
//    --no-still-picture    取消静止图像标志（对 AVIF 无效不推荐）
//    --color-range <range> 色彩范围，默认 pc（全范围）
//    --no-xpsnr            不计算 XPSNR 指标
//    -v, --verbose         输出详细执行信息
//
//  示例：
//    AVIF-CRF-Sweep -i photo.png --crf-min 20 --crf-max 40 -v
//    AVIF-CRF-Sweep --crf 32 -o results
//
//  输出：
//    - 在输出目录下生成 report.csv，包含各 CRF 的文件大小和所有指标
//    - 临时文件存放在输出目录的 _temp 子文件夹下，运行结束后自动清除
// ===================================================================



// ========== 控制台快速编辑禁用（RAII） ==========
struct ConsoleQuickEditDisabler
{
    DWORD originalMode = 0;
    bool valid = false;

    ConsoleQuickEditDisabler()
    {
        HANDLE hConsole = GetStdHandle(STD_INPUT_HANDLE);
        if (hConsole != INVALID_HANDLE_VALUE &&
            GetConsoleMode(hConsole, &originalMode))
        {
            // 清除快速编辑和鼠标输入模式
            DWORD newMode = originalMode & ~(ENABLE_QUICK_EDIT_MODE | ENABLE_MOUSE_INPUT);
            SetConsoleMode(hConsole, newMode);
            valid = true;
        }
    }

    ~ConsoleQuickEditDisabler()
    {
        if (valid)
        {
            HANDLE hConsole = GetStdHandle(STD_INPUT_HANDLE);
            SetConsoleMode(hConsole, originalMode);
        }
    }
};


// ==================== 命令行参数 ====================
struct Args
{
    std::string input;
    std::string output_dir = "./output";   // 原来为 "./crf_output"，改为 "./output"
    std::string encoder = "libaom-av1";
    std::string pix_fmt = "yuv444p";
    std::string aom_params;
    bool use_default_aom = true;
    int cpu_used = 2;
    int tile_cols = -1;
    int row_mt = 1;
    int threads = 0;
    bool still_picture = true;
    std::string color_range = "pc";
    bool verbose = false;
    bool compute_xpsnr = true;

    int crf_min = 0;
    int crf_max = 63;
    bool crf_single = false;

    int svt_preset = 0;
    std::string svt_params;

    // 内部使用的工具路径（由程序自动解析，不暴露给命令行）
    std::string ffmpeg = "ffmpeg";
    std::string ffprobe = "ffprobe";
    std::string ssimulacra2 = "ssimulacra2.exe";
    std::string butteraugli = "butteraugli_main.exe";
};

// ==================== 工具函数 ====================
std::string trim(const std::string& s)
{
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return "";
    size_t end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

// 获取可执行文件所在目录
fs::path get_exe_dir()
{
#ifdef _WIN32
    wchar_t buffer[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        fs::path exe_path(buffer);
        return exe_path.parent_path();
    }
#endif
    return fs::current_path();
}

// 解析外部工具路径：优先使用 exe_dir 下的版本，找不到则使用原名称（依赖 PATH）
std::string resolve_exe(const std::string& name, const fs::path& exe_dir)
{
    fs::path local = exe_dir / name;
    std::error_code ec;
    if (fs::exists(local, ec) && !ec) {
        return local.string();
    }
    return name; // 依赖 PATH
}

// 浮点数转字符串：保留足够精度，不添加多余零
std::string double_to_string_precise(double v)
{
    std::ostringstream oss;
    oss << std::setprecision(std::numeric_limits<double>::max_digits10) << v;
    return oss.str();
}

int auto_tile_cols(unsigned int cores_hint = 0)
{
    if (cores_hint == 0) cores_hint = std::thread::hardware_concurrency();
    if (cores_hint == 0) cores_hint = 4;
    return (std::clamp)(static_cast<int>(std::log2(cores_hint)), 1, 4);   // 用括号防止宏问题
}

int legal_tile_cols(int img_width, int base_tile_cols, bool is_libaom = true)
{
    if (img_width <= 0) return base_tile_cols;
    int max_cols_log2 = 0;
    int max_tiles = img_width / 256;
    if (max_tiles >= 2) {
        max_cols_log2 = static_cast<int>(std::floor(std::log2(max_tiles)));
    }
    int min_cols_log2 = 0;
    while (std::ceil(static_cast<double>(img_width) / (1LL << min_cols_log2)) > 4096)
        min_cols_log2++;
    return (std::clamp)(base_tile_cols, min_cols_log2, max_cols_log2);
}

std::string exec(const std::string& cmd)
{
    std::string result;
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return "";
    constexpr size_t buf_size = 4096;
    char buffer[buf_size];
    while (fgets(buffer, buf_size, pipe) != nullptr)
        result += buffer;
    pclose(pipe);
    return result;
}

// 执行命令并读取二进制输出到 vector<uint8_t>
std::vector<uint8_t> exec_binary(const std::string& cmd)
{
    std::vector<uint8_t> data;
    FILE* pipe = popen(cmd.c_str(), "rb");
    if (!pipe) return data;
    constexpr size_t buf_size = 4096;
    uint8_t buffer[buf_size];
    size_t n;
    while ((n = fread(buffer, 1, buf_size, pipe)) > 0) 
    {
        data.insert(data.end(), buffer, buffer + n);
    }
    pclose(pipe);
    return data;
}




long long file_size_ll(const fs::path& p)
{
    std::error_code ec;
    auto sz = fs::file_size(p, ec);
    if (ec) return -1;
    return static_cast<long long>(sz);
}

std::pair<int, int> image_resolution(const fs::path& input, const std::string& ffprobe_path)
{
    std::string cmd = ffprobe_path + " -v error -select_streams v:0 -show_entries stream=width,height -of csv=p=0 \"" +
        input.string() + "\"";
    std::string out = trim(exec(cmd));
    size_t comma = out.find(',');
    if (comma == std::string::npos) return { 0, 0 };
    int w = std::stoi(out.substr(0, comma));
    int h = std::stoi(out.substr(comma + 1));
    return { w, h };
}

int get_source_bit_depth(const fs::path& input, const std::string& ffprobe_path)
{
    int depth = 8;
    std::string cmd = ffprobe_path + " -v error -select_streams v:0 -show_entries stream=pix_fmt -of csv=p=0 \"" +
        input.string() + "\"";
    std::string fmt = trim(exec(cmd));
    if (fmt.find("10le") != std::string::npos || fmt.find("p10") != std::string::npos)
        depth = 10;
    return depth;
}

// 自然排序比较：将字符串的数字部分作为数值比较，其余按字符比较
// 例如 "photo2.png" < "photo10.png"
bool natural_compare(const std::string& a, const std::string& b)
{
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) 
    {
        // 如果当前位置都是数字，则提取连续数字比较数值
        if (std::isdigit(static_cast<unsigned char>(a[i])) && std::isdigit(static_cast<unsigned char>(b[j]))) 
        {
            // 前导零跳过（空数字视为0）
            size_t start_a = i, start_b = j;
            while (i < a.size() && std::isdigit(static_cast<unsigned char>(a[i]))) i++;
            while (j < b.size() && std::isdigit(static_cast<unsigned char>(b[j]))) j++;
            std::string num_a = a.substr(start_a, i - start_a);
            std::string num_b = b.substr(start_b, j - start_b);
            // 去除前导零（或直接比较字符串长度，再比较字符串）
            // 简单做法：先比较数值（可能溢出 long long，对文件名长度安全）
            unsigned long long va = 0, vb = 0;
            try { va = std::stoull(num_a); }
            catch (...) {}
            try { vb = std::stoull(num_b); }
            catch (...) {}
            if (va != vb) return va < vb;
            // 数值相等则按原始数字字符串长度（较短者更小）和字典序
            if (num_a.size() != num_b.size()) return num_a.size() < num_b.size();
            // 完全相同，继续循环
        }
        else 
        {
            // 一般字符直接按 unsigned char 比较
            if (static_cast<unsigned char>(a[i]) != static_cast<unsigned char>(b[j]))
                return static_cast<unsigned char>(a[i]) < static_cast<unsigned char>(b[j]);
            i++; j++;
        }
    }
    // 若前缀相同，长度较短的在前
    return a.size() < b.size();
}

// ==================== 编码命令构建 ====================
std::string build_encode_cmd(const Args& args, int crf, const fs::path& input,
    const fs::path& output, int img_width, int img_height)
{
    std::ostringstream cmd;
    cmd << args.ffmpeg << " -loglevel error -hide_banner -i \"" << input.string() << "\" ";
    cmd << "-c:v " << args.encoder;
    cmd << " -crf " << crf;
    cmd << " -pix_fmt " << args.pix_fmt;
    cmd << " -color_range " << args.color_range;
    cmd << " -color_primaries bt709 -color_trc iec61966-2-1 -colorspace bt709";

    bool is_libaom = args.encoder.rfind("libaom", 0) == 0;
    bool is_svt = args.encoder.rfind("libsvtav1", 0) == 0;

    if (is_libaom) 
    {
        cmd << " -cpu-used " << args.cpu_used;
        int base_tc = args.tile_cols >= 0 ? args.tile_cols : auto_tile_cols();
        int tc = legal_tile_cols(img_width, base_tc, true);
        cmd << " -tile-columns " << tc << " -tile-rows 0";
        if (args.threads == 1)
            cmd << " -row-mt 0";
        else
            cmd << " -row-mt " << args.row_mt;
        if (args.still_picture)
            cmd << " -still-picture 1";
        if (!args.aom_params.empty()) 
        {
            cmd << " -aom-params " << args.aom_params;
        }
        else if (args.use_default_aom) 
        {
            std::string default_aom =
                "aq-mode=3:deltaq-mode=0:enable-chroma-deltaq=1:sharpness=0:"
                "enable-qm=1:enable-restoration=1:enable-cdef=1:"
                "enable-global-motion=1:enable-warped-motion=1:"
                "enable-obmc=1:enable-ref-frame-mvs=1:"
                "enable-tx64=1:enable-dist-wtd-comp=1:"
                "enable-rect-tx=1:enable-1to4-partitions=1:"
                "enable-ab-partitions=1:enable-rect-partitions=1";
            cmd << " -aom-params " << default_aom;
        }
    }
    else if (is_svt) {
        cmd << " -preset " << args.svt_preset;
        std::string svt_param_str;
        std::string builtin_svt = "tune=3:keyint=1:avif=1:film-grain=0:enable-qm=1:qm-min=0:qm-max=8";
        if (!args.svt_params.empty())
            svt_param_str = args.svt_params;
        else
            svt_param_str = builtin_svt;
        if (!svt_param_str.empty())
            cmd << " -svtav1-params \"" << svt_param_str << "\"";
        if (img_width > 4096) 
        {
            int base_tc = args.tile_cols >= 0 ? args.tile_cols : 0;
            int tc = legal_tile_cols(img_width, base_tc, false);
            if (tc > 0) cmd << " -tile-columns " << tc << " -tile-rows 0";
        }
    }
    else 
    {
        cmd << " -cpu-used " << args.cpu_used;
    }

    if (args.threads > 0)
        cmd << " -threads " << args.threads;

    cmd << " -frames:v 1 -y \"" << output.string() << "\" 2>&1";
    return cmd.str();
}

// ==================== VMAF 与 XPSNR ====================
std::string vmaf_metrics(const fs::path& ref, const fs::path& dist, const fs::path& work_dir,
    const std::string& ffmpeg_path, const std::string& ffprobe_path)
{
    auto [w1, h1] = image_resolution(ref, ffprobe_path);
    auto [w2, h2] = image_resolution(dist, ffprobe_path);
    int w = (std::min)(w1, w2);
    int h = (std::min)(h1, h2);

    // 构造绝对路径，并将盘符后的冒号转义为 \: ，避免被 filter 误解析
    fs::path json_path = work_dir / "vmaf.json";
    std::string json_str = json_path.string();
    // 将路径中的第一个冒号（即盘符后的冒号）转义
    size_t colon = json_str.find(':');
    if (colon != std::string::npos) {
        json_str.insert(colon, "\\");      // 变成 "D\:..."
    }
    // 为了兼容性，将所有反斜杠替换为正斜杠（ffmpeg 支持 linux 风格路径）
    std::replace(json_str.begin(), json_str.end(), '\\', '/');

    std::ostringstream filter;
    filter << "[0:v]scale=" << w << ":" << h << "[ref];"
        << "[1:v]scale=" << w << ":" << h << "[dist];"
        << "[ref][dist]libvmaf=feature=name=psnr|name=float_ssim|name=float_ms_ssim:"
        << "model='version=vmaf_float_v0.6.1':"
        << "log_path=" << json_str          // 已转义的绝对路径，安全
        << ":log_fmt=json:n_threads=4";

    std::ostringstream cmd;
    cmd << ffmpeg_path << " -loglevel error -hide_banner -i \"" << ref.string() << "\" -i \"" << dist.string() << "\" "
        << "-filter_complex \"" << filter.str() << "\" -frames:v 1 -f null - 2>&1";

    // 无需切换工作目录，直接执行即可
    exec(cmd.str());

    return json_path.string();
}

struct VmafMetrics 
{
    double ssim = -1.0;
    double psnr_y = -1.0;
    double ms_ssim = -1.0;
    double vmaf = -1.0;
};

VmafMetrics parse_vmaf_json(const fs::path& json_file)
{
    VmafMetrics m;
    std::ifstream ifs(json_file);
    if (!ifs) return m;
    json j;
    try {
        ifs >> j;
        auto& pooled = j["pooled_metrics"];
        if (pooled.contains("float_ssim"))
            m.ssim = pooled["float_ssim"]["mean"].get<double>();
        if (pooled.contains("psnr_y"))
            m.psnr_y = pooled["psnr_y"]["mean"].get<double>();
        if (pooled.contains("float_ms_ssim"))
            m.ms_ssim = pooled["float_ms_ssim"]["mean"].get<double>();
        if (pooled.contains("vmaf"))
            m.vmaf = pooled["vmaf"]["mean"].get<double>();
    }
    catch (...) {}
    return m;
}

struct XpsnrChannels
{
    double y = -1.0, u = -1.0, v = -1.0;
};

XpsnrChannels compute_xpsnr(const fs::path& ref, const fs::path& dist, int bit_depth, const std::string& ffmpeg_path)
{
    XpsnrChannels res;
    std::string pix_fmt = (bit_depth == 10) ? "yuv444p10le" : "yuv444p";

    std::ostringstream cmd;
    cmd << ffmpeg_path << " -loglevel error -hide_banner -i \"" << dist.string() << "\" -i \"" << ref.string() << "\" "
        << "-lavfi \""
        << "[0:v]settb=AVTB,setpts=PTS-STARTPTS,"
        << "scale=in_range=pc:out_range=pc,"
        << "format=" << pix_fmt << ","
        << "pad=iw:ceil(ih/2)*2:0:0:color=black[dist];"
        << "[1:v]settb=AVTB,setpts=PTS-STARTPTS,"
        << "scale=in_range=pc:out_range=pc,"
        << "format=" << pix_fmt << ","
        << "pad=iw:ceil(ih/2)*2:0:0:color=black[ref];"
        << "[dist][ref]xpsnr\" "
        << "-f null - 2>&1";

    std::string output = exec(cmd.str());
    std::regex re(R"(XPSNR\s+y:\s*([0-9.]+)\s+u:\s*([0-9.]+)\s+v:\s*([0-9.]+))");
    std::smatch match;
    if (std::regex_search(output, match, re)) {
        try {
            res.y = std::stod(match[1]);
            res.u = std::stod(match[2]);
            res.v = std::stod(match[3]);
        }
        catch (...) {}
    }
    return res;
}

double compute_wxpsnr(double y, double u, double v, int bit_depth)
{
    if (y < 0 || u < 0 || v < 0) return -1.0;
    double max_val = (bit_depth == 10) ? 1023.0 : 255.0;
    double max_val_sq = max_val * max_val;
    double mse_y = max_val_sq * std::pow(10.0, -y / 10.0);
    double mse_u = max_val_sq * std::pow(10.0, -u / 10.0);
    double mse_v = max_val_sq * std::pow(10.0, -v / 10.0);
    double weighted_mse = (6.0 * mse_y + 1.0 * mse_u + 1.0 * mse_v) / 8.0;
    if (weighted_mse <= 0.0) return -1.0;
    return 10.0 * std::log10(max_val_sq / weighted_mse);
}

// ==================== SSIMULACRA2 & Butteraugli ====================
double run_ssimulacra2(const fs::path& ref, const fs::path& dist, const std::string& exe_path)
{
    std::string cmd = exe_path + " \"" + ref.string() + "\" \"" + dist.string() + "\"";
    std::string output = exec(cmd);
    std::string trimmed = trim(output);
    if (trimmed.empty()) 
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
    try 
    {
        return std::stod(trimmed);   // 可以是任意数值，包括负数
    }
    catch (...) 
    {
        return std::numeric_limits<double>::quiet_NaN();
    }
}

std::pair<double, double> run_butteraugli(const fs::path& ref, const fs::path& dist, const fs::path& diff,
    const std::string& exe_path)
{
    std::string cmd = exe_path + " \"" + ref.string() + "\" \"" + dist.string() + "\" --distmap \"" + diff.string() + "\"";
    std::string output = exec(cmd);

    double raw = std::numeric_limits<double>::quiet_NaN();
    double p3 = std::numeric_limits<double>::quiet_NaN();

    // 提取第一个浮点数作为原始 perceptual error
    std::regex re_raw(R"(^(\d+\.?\d*))");               // 行首的数字
    std::smatch m;
    if (std::regex_search(output, m, re_raw)) 
    {
        try { raw = std::stod(m[1]); }
        catch (...) {}
    }

    // 提取 3-norm
    std::regex re_p3(R"(3-norm:\s*(\d+\.?\d*))");
    if (std::regex_search(output, m, re_p3)) 
    {
        try { p3 = std::stod(m[1]); }
        catch (...) {}
    }

    return { raw, p3 };
}


// ==================== GMSD (使用ffmpeg解码为灰度图) ====================
std::vector<uint8_t> decode_gray_ffmpeg(const fs::path& img, int& w, int& h,
    const std::string& ffmpeg_path, const std::string& ffprobe_path)
{
    auto [width, height] = image_resolution(img, ffprobe_path);
    if (width <= 0 || height <= 0) return {};
    w = width;
    h = height;
    std::ostringstream cmd;
    cmd << ffmpeg_path
        << " -loglevel error -i \"" << img.string() << "\" "
        << "-vf format=gray "
        << "-f rawvideo -pix_fmt gray pipe:1";
    auto raw = exec_binary(cmd.str());
    if (raw.size() != static_cast<size_t>(w) * h) return {};
    return raw;
}
double compute_gmsd_ffmpeg(const fs::path& ref, const fs::path& dist,
    const std::string& ffmpeg_path, const std::string& ffprobe_path)
{
    int w1, h1, w2, h2;
    auto R = decode_gray_ffmpeg(ref, w1, h1, ffmpeg_path, ffprobe_path);
    auto D = decode_gray_ffmpeg(dist, w2, h2, ffmpeg_path, ffprobe_path);
    if (R.empty() || D.empty() || w1 != w2 || h1 != h2) return -1.0;
    const int w = w1, h = h1;
    const double C = 0.0026;
    std::vector<double> gms;
    gms.reserve((w - 2) * (h - 2));
    auto idx = [&](int x, int y) { return y * w + x; };
    for (int y = 1; y < h - 1; ++y) 
    {
        for (int x = 1; x < w - 1; ++x) 
        {
            auto gx = [&](const std::vector<uint8_t>& img) 
                {
                return static_cast<double>(img[idx(x + 1, y)] - img[idx(x - 1, y)]);
                };
            auto gy = [&](const std::vector<uint8_t>& img) 
                {
                return static_cast<double>(img[idx(x, y + 1)] - img[idx(x, y - 1)]);
                };
            double grx = gx(R), gry = gy(R);
            double gdx = gx(D), gdy = gy(D);
            double gm_r = std::sqrt(grx * grx + gry * gry);
            double gm_d = std::sqrt(gdx * gdx + gdy * gdy);
            double gms_val = (2.0 * gm_r * gm_d + C) / (gm_r * gm_r + gm_d * gm_d + C);
            gms.push_back(gms_val);
        }
    }
    double mean = 0.0;
    for (double v : gms) mean += v;
    mean /= gms.size();
    double var = 0.0;
    for (double v : gms) var += (v - mean) * (v - mean);
    var /= gms.size();
    return std::sqrt(var);
}

// 查找 PNG 文件中第一个有效 IEND 块的结束偏移量（IEND+8 字节）
// 返回 -1 表示未找到；若文件干净则返回文件总长度
static std::ptrdiff_t find_iend_end_offset(const std::vector<uint8_t>& data)
{
    const size_t len = data.size();
    if (len < 12) return -1;

    for (size_t i = 0; i <= len - 12; ++i)
    {
        // 检查 "IEND" 类型码（偏移 +4 ~ +7）
        if (data[i + 4] == 'I' && data[i + 5] == 'E' &&
            data[i + 6] == 'N' && data[i + 7] == 'D')
        {
            // 前 4 字节为块长度，IEND 块必须为 0
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 0)
            {
                return static_cast<std::ptrdiff_t>(i + 8); // 跳过整个 IEND 块
            }
        }
    }
    return -1;
}

// 若 PNG 文件 IEND 后有额外字节，则在 temp_dir 中创建干净副本；
// 否则直接返回原路径。临时文件会随 temp_dir 一起被清理。
fs::path sanitize_png(const fs::path& png_path, const fs::path& temp_dir)
{
    std::string ext = png_path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (ext != ".png")
        return png_path;   // 非 PNG 不处理

    // 读取整个文件
    std::ifstream in(png_path, std::ios::binary | std::ios::ate);
    if (!in) {
        std::cerr << "Warning: cannot open " << png_path << " for sanitizing.\n";
        return png_path;
    }
    std::streamsize sz = in.tellg();
    in.seekg(0);
    std::vector<uint8_t> data(static_cast<size_t>(sz));
    if (!in.read(reinterpret_cast<char*>(data.data()), sz)) {
        std::cerr << "Warning: failed to read " << png_path << " for sanitizing.\n";
        return png_path;
    }
    in.close();

    std::ptrdiff_t end_off = find_iend_end_offset(data);
    if (end_off < 0 || static_cast<size_t>(end_off) == data.size())
        return png_path;   // 未找到 IEND 或文件已经干净

    // 有尾部污染，写入干净副本
    fs::path clean = temp_dir / (png_path.stem().string() + "_sanitized.png");
    std::ofstream out(clean, std::ios::binary);
    if (!out) {
        std::cerr << "Warning: cannot create sanitized PNG " << clean << "\n";
        return png_path;
    }
    out.write(reinterpret_cast<const char*>(data.data()), end_off);
    out.close();
    return clean;
}


// ==================== 参数解析 ====================
Args parse_args(int argc, char* argv[], const fs::path& exe_dir)
{
    Args args;
    // 原有参数解析循环（保持不变）
    for (int i = 1; i < argc; ++i)
    {
        std::string arg = argv[i];
        auto get_next = [&]() -> std::string 
            {
            if (++i >= argc) throw std::runtime_error("Missing value for " + arg);
            return argv[i];
            };
        if (arg == "-i" || arg == "--input") args.input = get_next();
        else if (arg == "-o" || arg == "--output-dir") args.output_dir = get_next();
        else if (arg == "--encoder") args.encoder = get_next();
        else if (arg == "--pix-fmt") args.pix_fmt = get_next();
        else if (arg == "--cpu-used") args.cpu_used = std::stoi(get_next());
        else if (arg == "--tile-cols") args.tile_cols = std::stoi(get_next());
        else if (arg == "--row-mt") args.row_mt = std::stoi(get_next());
        else if (arg == "--threads") args.threads = std::stoi(get_next());
        else if (arg == "--aom-params")
        {
            args.aom_params = get_next();
            args.use_default_aom = false;
        }
        else if (arg == "--no-default-aom")
        {
            args.use_default_aom = false;
        }
        else if (arg == "--svt-preset") args.svt_preset = std::stoi(get_next());
        else if (arg == "--svt-params") args.svt_params = get_next();
        else if (arg == "--no-still-picture") args.still_picture = false;
        else if (arg == "--color-range") args.color_range = get_next();
        else if (arg == "--no-xpsnr") args.compute_xpsnr = false;
        else if (arg == "-v" || arg == "--verbose") args.verbose = true;
        else if (arg == "--crf") 
        {
            int val = std::stoi(get_next());
            args.crf_min = args.crf_max = val;
            args.crf_single = true;
        }
        else if (arg == "--crf-min")
        {
            args.crf_min = std::stoi(get_next());
        }
        else if (arg == "--crf-max")
        {
            args.crf_max = std::stoi(get_next());
        }
        else throw std::runtime_error("Unknown argument: " + arg);
    }

    // -- 新增：默认输入目录（处理文件夹下所有图片） --
    if (args.input.empty())
    {
        fs::path input_dir = exe_dir / "input";
        if (!fs::exists(input_dir) || !fs::is_directory(input_dir))
            throw std::runtime_error("No input specified and ./input directory not found.");
        args.input = fs::absolute(input_dir).string();
    }

    // CRF 范围检查
    if (args.crf_min < 0 || args.crf_max > 63 || args.crf_min > args.crf_max)
        throw std::runtime_error("CRF range invalid (must be 0-63 and min <= max).");
    //                                                        ↑ 使用普通 ASCII 连字符
    if (args.input.empty()) throw std::runtime_error("Input file is required (-i)");

    return args;
}

// ==================== 主流程 ====================
// ==================== 主流程 ====================
int main(int argc, char* argv[])
{
    try 
    {
        ConsoleQuickEditDisabler quickEditDisabler;
        auto total_start = std::chrono::steady_clock::now();

        fs::path exe_dir = get_exe_dir();
        Args args = parse_args(argc, argv, exe_dir);

        // 解析工具路径
        args.ffmpeg = resolve_exe("ffmpeg", exe_dir);
        args.ffprobe = resolve_exe("ffprobe", exe_dir);
        args.ssimulacra2 = resolve_exe("ssimulacra2.exe", exe_dir);
        args.butteraugli = resolve_exe("butteraugli_main.exe", exe_dir);

        if (args.verbose) 
        {
            std::cout << "Using ffmpeg: " << args.ffmpeg << std::endl;
            std::cout << "Using ffprobe: " << args.ffprobe << std::endl;
            std::cout << "Using ssimulacra2.exe: " << args.ssimulacra2 << std::endl;
            std::cout << "Using butteraugli_main.exe: " << args.butteraugli << std::endl;
        }

        // ----- 收集待处理文件列表 -----
                // ----- 收集待处理文件列表 -----
        fs::path input_path(args.input);
        std::vector<fs::path> files_to_process;

        if (fs::is_directory(input_path)) 
        {
            // 遍历目录下所有常规文件
            for (const auto& entry : fs::directory_iterator(input_path)) 
            {
                if (entry.is_regular_file()) 
                {
                    files_to_process.push_back(entry.path());
                }
            }
            if (files_to_process.empty()) 
            {
                throw std::runtime_error("No files found in directory: " + input_path.string());
            }

            // 按文件名自然排序（例如 image2.png 在 image10.png 之前）
            std::sort(files_to_process.begin(), files_to_process.end(),
                [](const fs::path& a, const fs::path& b) 
                {
                    return natural_compare(a.filename().string(), b.filename().string());
                });
        }
        else {
            // 单个文件
            if (!fs::exists(input_path)) 
            {
                throw std::runtime_error("Input file not found: " + input_path.string());
            }
            files_to_process.push_back(input_path);
        }

        // 准备输出目录
        fs::path output_dir(args.output_dir);
        fs::create_directories(output_dir);

        // 创建 CSV 文件（所有结果写入同一个文件）
        fs::path csv_path = output_dir / "report.csv";
        std::ofstream csv(csv_path);
        // 表头（只写一次，加入 GMSD 列）
        csv << "Filename,CRF,Size(B),SSIM,SSIM-Y(dB),MS-SSIM,VMAF,"
            << "XPSNR-Y,XPSNR-U,XPSNR-V,W-XPSNR,"
            << "SSIMULACRA2,Butteraugli_Raw,Butteraugli_3norm,GMSD,Time(ms),Status\n";

        // ----- 逐个文件处理 -----
        for (const auto& file_path : files_to_process) 
        {
            std::string base_name = file_path.stem().string();

            // 获取图像信息
            auto [src_w, src_h] = image_resolution(file_path, args.ffprobe);
            if (src_w <= 0 || src_h <= 0) {
                std::cerr << "Skipping " << file_path << ": cannot read dimensions\n";
                continue;
            }
            int bit_depth = get_source_bit_depth(file_path, args.ffprobe);

            std::cout << "\nProcessing: " << base_name
                << "  " << src_w << "x" << src_h
                << "  bit_depth=" << bit_depth << "\n";
            std::cout << "Encoder: " << args.encoder << "  pix_fmt: " << args.pix_fmt << "\n";
            std::cout << "CRF range: " << args.crf_min << " to " << args.crf_max << "\n";

            // 每个文件使用独立的临时目录（避免冲突，处理完删除）
            fs::path work_dir = output_dir / ("_temp_" + base_name);
            fs::create_directories(work_dir);

            // 为 SSIMULACRA2 / Butteraugli / GMSD 准备 PNG 参考（如果是非 PNG 输入）
            fs::path ref_for_tools = file_path;
            std::string input_ext = file_path.extension().string();
            std::transform(input_ext.begin(), input_ext.end(), input_ext.begin(), ::tolower);
            if (input_ext != ".png") {
                fs::path ref_png = work_dir / "ref_for_tools.png";
                std::string conv_cmd = args.ffmpeg + " -y -loglevel error -i \""
                    + file_path.string() + "\" -pix_fmt rgb24 \""
                    + ref_png.string() + "\" 2>&1";
                exec(conv_cmd);
                if (fs::exists(ref_png)) 
                {
                    ref_for_tools = ref_png;
                    if (args.verbose) std::cout << "Converted reference to PNG: " << ref_png << std::endl;
                }
                else 
                {
                    std::cerr << "Warning: Could not convert reference to PNG, some metrics may fail.\n";
                }
            }

            // 清洗参考 PNG 的尾部污染（如果存在）
            fs::path clean_ref = sanitize_png(ref_for_tools, work_dir);
            if (clean_ref != ref_for_tools)
            {
                if (args.verbose)
                    std::cout << "Sanitized PNG reference: " << clean_ref.filename() << std::endl;
            }
            ref_for_tools = clean_ref;

            // ----- 遍历 CRF 值 -----
            for (int crf = args.crf_min; crf <= args.crf_max; ++crf) 
            {
                std::ostringstream avif_name;
                avif_name << base_name << "_CRF" << crf << ".avif";
                fs::path avif_file = output_dir / avif_name.str();
                std::string avif_filename = avif_name.str();

                // 编码
                auto encode_start = std::chrono::steady_clock::now();
                std::string enc_cmd = build_encode_cmd(args, crf, file_path, avif_file, src_w, src_h);
                if (args.verbose) std::cout << "Encoding CRF=" << crf << " ...\n";
                exec(enc_cmd);

                bool encode_ok = fs::exists(avif_file) && file_size_ll(avif_file) > 100;
                long long sz = encode_ok ? file_size_ll(avif_file) : 0;
                auto encode_end = std::chrono::steady_clock::now();
                auto encode_ms = std::chrono::duration_cast<std::chrono::milliseconds>(encode_end - encode_start).count();

                if (!encode_ok) 
                {
                    std::cout << "  CRF " << crf << " FAIL\n";
                    csv << avif_filename << "," << crf << ",0,N/A,N/A,N/A,N/A,N/A,N/A,N/A,N/A,N/A,N/A,N/A,N/A,"
                        << encode_ms << ",FAIL\n";
                    if (fs::exists(avif_file)) fs::remove(avif_file);
                    continue;
                }

                // 解码为 PNG
                fs::path decoded_png = work_dir / (base_name + "_CRF" + std::to_string(crf) + "_decoded.png");
                std::string decode_cmd = args.ffmpeg + " -y -loglevel error -i \""
                    + avif_file.string() + "\" \"" + decoded_png.string() + "\" 2>&1";
                exec(decode_cmd);
                bool decode_ok = fs::exists(decoded_png);

                // VMAF
                VmafMetrics vm;
                if (decode_ok) 
                {
                    std::string vmaf_log = vmaf_metrics(file_path, decoded_png, work_dir, args.ffmpeg, args.ffprobe);
                    vm = parse_vmaf_json(work_dir / "vmaf.json");
                    if (fs::exists(work_dir / "vmaf.json")) fs::remove(work_dir / "vmaf.json");
                }
                else 
                {
                    std::cout << "  CRF " << crf << " decode failed, metrics skipped\n";
                }

                // XPSNR
                double xpsnr_y = -1.0, xpsnr_u = -1.0, xpsnr_v = -1.0, wxpsnr = -1.0;
                if (args.compute_xpsnr && decode_ok) 
                {
                    XpsnrChannels xch = compute_xpsnr(file_path, decoded_png, bit_depth, args.ffmpeg);
                    xpsnr_y = xch.y; xpsnr_u = xch.u; xpsnr_v = xch.v;
                    if (xpsnr_y >= 0 && xpsnr_u >= 0 && xpsnr_v >= 0)
                        wxpsnr = compute_wxpsnr(xpsnr_y, xpsnr_u, xpsnr_v, bit_depth);
                }

                // SSIMULACRA2, Butteraugli, GMSD
                double ssimulacra2 = -1.0;
                double butteraugli_raw = -1.0;
                double butteraugli_3norm = -1.0;
                double gmsd = -1.0;
                if (decode_ok) 
                {
                    fs::path diff_png = work_dir / (base_name + "_CRF" + std::to_string(crf) + "_diff.png");
                    ssimulacra2 = run_ssimulacra2(ref_for_tools, decoded_png, args.ssimulacra2);
                    auto [raw, p3] = run_butteraugli(ref_for_tools, decoded_png, diff_png, args.butteraugli);
                    butteraugli_raw = raw;
                    butteraugli_3norm = p3;
                    gmsd = compute_gmsd_ffmpeg(ref_for_tools, decoded_png, args.ffmpeg, args.ffprobe);
                    if (fs::exists(diff_png)) fs::remove(diff_png);
                }

                // 清理解码 PNG
                if (fs::exists(decoded_png)) fs::remove(decoded_png);

                // 写入 CSV
                csv << avif_filename << ","
                    << crf << "," << sz << ","
                    << (vm.ssim >= 0 ? double_to_string_precise(vm.ssim) : "N/A") << ","
                    << (vm.psnr_y >= 0 ? double_to_string_precise(vm.psnr_y) : "N/A") << ","
                    << (vm.ms_ssim >= 0 ? double_to_string_precise(vm.ms_ssim) : "N/A") << ","
                    << (vm.vmaf >= 0 ? double_to_string_precise(vm.vmaf) : "N/A") << ","
                    << (xpsnr_y >= 0 ? double_to_string_precise(xpsnr_y) : "N/A") << ","
                    << (xpsnr_u >= 0 ? double_to_string_precise(xpsnr_u) : "N/A") << ","
                    << (xpsnr_v >= 0 ? double_to_string_precise(xpsnr_v) : "N/A") << ","
                    << (wxpsnr >= 0 ? double_to_string_precise(wxpsnr) : "N/A") << ","
                    << (!std::isnan(ssimulacra2) ? double_to_string_precise(ssimulacra2) : "N/A") << ","
                    << (butteraugli_raw >= 0 ? double_to_string_precise(butteraugli_raw) : "N/A") << ","
                    << (butteraugli_3norm >= 0 ? double_to_string_precise(butteraugli_3norm) : "N/A") << ","
                    << (gmsd >= 0 ? double_to_string_precise(gmsd) : "N/A") << ","
                    << encode_ms << ",OK\n";


                std::cout << "  CRF " << crf << " OK  size=" << sz
                    << "  VMAF=" << (vm.vmaf >= 0 ? double_to_string_precise(vm.vmaf) : "N/A")
                    << "  W-XPSNR=" << (wxpsnr >= 0 ? double_to_string_precise(wxpsnr) : "N/A")
                    << "  SSIMU2=" << (!std::isnan(ssimulacra2) ? double_to_string_precise(ssimulacra2) : "N/A")
                    << "  Butteraugli(3norm)=" << (butteraugli_3norm >= 0 ? double_to_string_precise(butteraugli_3norm) : "N/A")
                    << "  GMSD=" << (gmsd >= 0 ? double_to_string_precise(gmsd) : "N/A")
                    << "\n";
            }

            // 清理当前文件的临时目录
            fs::remove_all(work_dir);
        }

        csv.close();
        std::cout << "\nDone. CSV saved to: " << csv_path << "\n";

        auto total_end = std::chrono::steady_clock::now();
        auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(total_end - total_start).count();
        double total_seconds = total_ms / 1000.0;
        std::cout << "Total time: " << std::fixed << std::setprecision(2) << total_seconds << " s\n";
    }
    catch (const std::exception& e) 
    {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }

    std::cout << "Press Enter to exit..." << std::flush;
    std::cin.clear();
    std::cin.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
    std::cin.get();
    return 0;
}