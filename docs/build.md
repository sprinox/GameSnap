# 构建与静态检查

## 工具链

- Visual Studio 2026 BuildTools（v145）、Windows SDK `10.0.28000.0`、C++23（`/std:c++latest`）、x64
- **工程不写死 `PlatformToolset`**，用 `$(DefaultPlatformToolset)`（VS 2022 → v143，VS 2026 → v145）。
  vcpkg 通过 `vswhere -latest` 用最新 MSVC 构建静态库；如果工程固定在旧 toolset 上，链接期会缺新版
  STL 的 `__std_*` 符号（`LNK2019: unresolved external symbol __std_rotate` 之类），CI 上尤其容易踩。
- 依赖由 vcpkg manifest 管理（`vcpkg.json`）：spdlog、fmt、cpptrace、concurrentqueue、yaml-cpp、cxxopts、
  libavif（启用 `aom` feature）、libwebp、libheif、x265、spng、libjpeg-turbo、cpu-features
- Debug/Release 全局按 `/arch:AVX2` 编译；启动时仍用 `cpu-features` 检查 AVX2 / F16C。
- `tonemap.hlsl` 作为项目的 `FxCompile` 项，由 MSBuild 直接调用 Windows SDK 的 `fxc` 预编译成
  `$(TargetDir)tonemap_cs.h`（例如 `x64\Release\tonemap_cs.h`），不写入源码目录；
  运行时只 `CreateComputeShader`，不再链接 `d3dcompiler`。
- 不使用 AVX-512，避免在消费级 CPU 上的兼容性问题。
- 修改 `vcpkg.json` 后执行 `vcpkg install --triplet x64-windows-static`，确保 libavif 带 AV1 编码器
- spdlog 通过 `SPDLOG_FMT_EXTERNAL` 链接 vcpkg 的 fmt，不使用 bundled fmt；代码统一 `fmt::format`
- 手柄使用 NuGet 包 `Microsoft.GameInput` 4.0.306，直接链接 `GameInput.lib`

## 构建

```powershell
msbuild .\GameSnap\GameSnap.vcxproj /p:Configuration=Release /p:Platform=x64
```

CI（`.github/workflows/ci.yml`）的 vcpkg 缓存 key 带上了 runner 镜像版本
（`${{ env.ImageVersion }}`）：镜像升级会换一套 MSVC，静态库必须按新 toolset 重编，
否则就会撞上上面说的 STL 符号不匹配。本地切换 VS 版本后请删除 `vcpkg_installed` 重装。

使用预编译头：`pch.h`（`/Yu`）由 `pch.cpp`（`/Yc`）生成，所有 `.cpp` 第一行包含它，全量构建约 26 秒。

Release 默认启用 clang-tidy。机器上没有 `clang-tidy.exe` 时会在 `Microsoft.Cpp.ClangTidy.targets` 报 `MSB6004`，
加 `/p:EnableClangTidyCodeAnalysis=false` 即可；编译和链接本身不受影响。

## 应用清单

`GameSnap/GameSnap.manifest` 通过 `<AdditionalManifestFiles>` 合并进 exe，项目链接设置声明：

- `requestedExecutionLevel: highestAvailable`：低层键盘钩子本身不要求管理员权限；管理员账户启动时使用可用的最高权限，以便监听高完整性级别的目标程序；标准用户仍可运行；
- `longPathAware: true`：配合系统 LongPathsEnabled，Win32 API 可处理最长约 32767 字符的路径；
- `dpiAware: True/PM`；
- `heapType: SegmentHeap`。

## 自检

```powershell
# 自检只在 Debug 构建里编进去（Release 为了体积把 -Selftest 相关代码编掉了）
.\GameSnap\x64\Debug\GameSnap.exe --selftest --out .\test
```

用合成纹理走完“staging → Map → 转换 → 编码 → 写盘”，不经过 WGC；输出格式取配置/命令行
（`--format-sdr` / `--format-hdr`）。例外：HDR 用例的 SDR 伴生文件固定写 PNG，这样自检末尾的
像素级校验（需要无损解码）在任何配置下都会执行。采集失败仍需看真实运行的日志。

自检还覆盖：FP16 就近偶数舍入及 SIMD 尾部、失败/乱序请求的 UI 序号、显示验证的尾部合并、
三任务并发重名写入、PNG/JPEG 短 EXIF 标题、JPEG 三通道输出、JXL PQ 10000 nit 元数据、
AUTO 的 AV1 专属参数隔离，以及负色/超白/奇数尺寸的 CPU/GPU 色调映射对比。
还覆盖 SDR/HDR 缩略图的通道顺序、letterbox、无 SRV 回退、HDR 原值保留，以及隐藏 DirectComposition
表面的 SDR→HDR→SDR→HDR→SDR 切换和像素回读（含 UI 白点和预乘透明度）。
测试输出写入指定目录（包括 `regression` 和 `collision-*` 子目录）；不会修改已有截图。

2026-11-15 在 RTX 4070 上验证 Debug/Release 构建和 GPU/AOM、CPU/JXL、GPU/SVT 三组自检；
五组色调映射对比的最大 8-bit 通道差为 0。属于合成纹理正确性验证，不代表真实游戏采集或性能基准。

真实 WGC 回调测试需额外显式选择（要求正常交互桌面，受限沙箱可能缺少捕获服务）：

```powershell
.\GameSnap\x64\Debug\GameSnap.exe --selftest-capture --config .\config.example.yaml --out .\build-preview-test
```

该测试额外进行 SDR/HDR/SDR 三次真实捕获，但不启动编码消费者：验证任务还未编码时，缩略图已经发布。
真实捕获帧只在内存中使用，不写屏幕图像；其余合成纹理自检仍照常写入指定测试目录。
2026-11-15 在 RTX 4070 桌面环境中通过，三次回调缩略图阶段约 6–10 ms；这是单次 Debug 功能验证记录，不是性能保证。
另以 `GAMESNAP_ENABLE_SELFTEST=1` 构建 Release 自检版本，验证 `/O3` 着色器；色调映射、缩略图及 Overlay 像素回读同样全部通过。

## clang-format

```powershell
$clangFormat = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin\clang-format.exe"
Push-Location .\GameSnap
Get-ChildItem *.h, *.cpp | ForEach-Object { & $clangFormat --style=file --fallback-style=none -i $_.Name }
Pop-Location
```

配置为 Google 基础风格 + 4 空格 + 不限列宽，并设置 `SortIncludes: Never`：
include 顺序有语义（`windows.h` 先于 WinRT、`GameInput.h` 在 `common.h` 之后、spdlog 宏在 `spdlog` 之前），自动重排会导致编译失败。

## clang-tidy

规则见 `GameSnap/.clang-tidy`：`bugprone-*`、`cert-*`、`clang-analyzer-*`、`concurrency-*` 为 error，
其余为 warning。BuildTools 不带 LLVM，需要改用装了 LLVM 组件的 VS Community：

```powershell
$msbuild = "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\MSBuild.exe"
$llvm    = "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\Llvm\x64\bin"
& $msbuild .\GameSnap\GameSnap.vcxproj /t:ClangTidy /p:Configuration=Release /p:Platform=x64 `
  /p:RunCodeAnalysis=false "/p:ClangTidyToolPath=$llvm" "/p:ClangTidyChecks="
```

`ClangTidyChecks` 置空是为了让 clang-tidy 读取项目内的 `.clang-tidy`，否则 VS 默认只跑 `clang-analyzer-*`。

命名约定：私有成员尾随下划线（`device_`），常量 `k` 前缀 camelBack（`kFramePoolBuffers`）。

代码不使用 `std::string` / `std::vector` / `std::array` 的 `at()`，统一用 `[]`，避免运行时边界检查；
`.clang-tidy` 相应关闭了 `cppcoreguidelines-pro-bounds-constant-array-index`，
以及会建议改为带检查访问的 `cppcoreguidelines-pro-bounds-avoid-unchecked-container-access`。

`// NOLINT(...)` 只用于无法避免的几类情况：Win32 的 `LPARAM` / `GWLP_USERDATA` 整数与指针转换、
析构与 `noexcept` 收尾路径里的空 catch、fmt 的配置宏。


## 一键构建脚本

```powershell
# -Selftest 会把 Configuration 强制成 Debug（自检只在 Debug 里编），这里不用再写 -Configuration
powershell -NoProfile -ExecutionPolicy Bypass -File .\build.ps1 -Rebuild -Tidy -Selftest
```

- `-Format`：格式化 `GameSnap/*.h/*.cpp`
- `-Tidy`：运行 clang-tidy
- `-Selftest`：构建后运行 `--selftest`
- `-Rebuild`：全量重建

脚本会自动查找 MSBuild、clang-format、clang-tidy。
