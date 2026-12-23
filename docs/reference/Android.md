# WSA（Gunyah 测试版）

## 2026-12-22 DMA 与安卓交帧复测

这轮仍只使用 `Validation/Dma-Swiotlb/Boot` 和 `Validation/VirtIO3D/Android-21/Android-test.raw`。宿主分区、super、原始 Android.raw 和稳定版 `Start-WSA.ps1` 没有写入。当前客体为 2 vCPU、6144 MiB，Android 内核报告 `6.12.74-android16-6-g3ec022196c4e-ab15076761-4k`，显示模式为 120 Hz。

### DMA 失败原因

384 MiB 的 restricted-DMA 池包含 196608 个 2 KiB slot。每个 slot 元数据为 24 字节，`kcalloc()` 需要一次取得约 4.5 MiB 的连续虚拟区，超过这份 4 KiB GKI 的 kmalloc 上限。失败栈是 `rmem_swiotlb_device_init -> __kmalloc_noprof`。实际 Linux 客体可见 384 MiB，另有 64 MiB GPU BAR，不能把 BAR 计入普通 RAM。

`android-6.12-restricted-dma.patch` 将 CPU-only slot 表改为 `kvcalloc/kvfree`。当前测试启动包是针对精确 Image SHA-256 的隔离 PGV 副本，使用 `vzalloc` 形式的等效修复。不是重新编译的通用内核，不能套到其他 GKI 版本。启动后 `/proc/vmallocinfo` 显示 `rmem_swiotlb_device_init ... pages=1152 vmalloc vpages`，内核没有再报 restricted-DMA 初始化失败。

### 安卓缓冲区实验

NDK `AImageReader` 的 maxImages 由 3 调为 4，只在 `Dma-Swiotlb/Native` 测试目录生效。每张图像的 acquire fence 与 `AImage_deleteAsync` 成对交回，释放 fence 通过 VirtIO GPU `FENCE_FD_OUT` 返回。4 缓冲比 3 缓冲更能吸收 SurfaceFlinger 的调度间隙。5 缓冲在相同 2-vCPU 客体上降到约 89 帧/秒，因此没有保留。

最新同一轮 Markor 文档的窗口输入结果如下。测试使用 120 Hz 虚拟显示和独立 Vulkan 窗口。

| 尺寸 | Android 提交 | Windows 窗口帧 | Janky | NDK 提交失败 | 同步回退 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 875×616 | 112.78/s | 112.86/s | 1.67% | 0 | 0 |
| 1294×989 | 112.53/s | 112.76/s | 2.29% | 0 | 0 |
| 1920×1080 | 约 65/s | 约 65/s | 17.32% | 0 | 0 |

旧的 3 缓冲版本在 1294×989 约 103/s。临时把 RenderEngine 和 Markor RenderThread 分别固定到两个 vCPU 后下降到约 69/s，已恢复默认调度。最新 simpleperf 采样中，RenderEngine 和 RenderThread 的主要样本仍在 gfxstream `AddressSpaceStream::readFully`、`vkGetFenceStatus` 和 `vkQueueWaitIdle`，因此当前主要瓶颈是客体 Vulkan 命令回包与围栏等待，不是 Windows 端 CPU 复制。

### 宿主缩放优化

`gfxstream-gunyah-windows.patch` 的测试版增加了同一窗口和同一 Vulkan 设备上的 producer 复用，连续缩放时避免重复创建交换链。独立合成测试的尺寸序列从 48 次交换链创建降到 4 次。宿主仍是一次同设备 GPU copy 或 blit，Qualcomm ICD 没有枚举可用的 Win32、DMA-BUF 或 AHardwareBuffer 外部内存导入，所以端到端零拷贝尚未成立。

可重复的测试入口是 `Prepare-WSADisplayTest.ps1` 和生成的 `Open-WSADisplayTest.ps1`。它们只建立隔离测试覆盖层，不启动客体也不安装驱动。`Open-WSADisplayTest.cmd` 可作为桌面快捷方式使用。原版稳定入口和稳定 renderer 没有被替换。

这条 Windows ARM64 后端面向 Piano 的 Android 子系统。宿主使用当前测试版 Mu 发布的 PGHY 接口调用 Gunyah RM。Android 有独立的 PGV 客体类型，通过 1 个代理调度 vCPU 直接进入 ARM64 内核，串口走 PL011。启动内存使用 Gunyah 的 LEND parcel，关机后执行 RM reset、回收 parcel、还原 SCM 权限并释放 VMID。

## 实机自检

从管理员 PowerShell 在预览包目录运行 `Test-PianoAndroidBoot.ps1`。默认出借 2 GiB，可用 `-MemoryMiB 512` 或 `-MemoryMiB 1024` 测试较小的内存。每个自检包约 2.5 MiB，内含裸机 AArch64 代码和合成启动数据。它检查 ARM64 入口收到的 DTB、initramfs 在客体中的位置和 Android bootconfig 的校验和，然后打印 `PIANO_ANDROID_BOOT_CONTRACT_OK` 并通过 PSCI 关机。Windows 脚本还检查启动、停止与资源回收结果，并把串口和 RM 记录写入 `Results`。测试包使用本机已有的测试签名和当前启动的 PGHY。

## Android 启动包

`build_android_guest.py` 打包为本虚拟硬件构建的原生 ARM64 4 KiB 页内核、准备好的 Android initramfs 和 bootconfig。若构建单独生成 vendor ramdisk，用 `--vendor-ramdisk` 指定。它在 DTB 写入 initramfs 的地址，并按 Linux bootconfig 规范附加数据、填充、长度、校验和与签名标记。启动包支持 64 MiB 至 4 GiB 与 `--cpus 1` 或 `--cpus 2`，实际可用值取决于宿主内存和 RM 内存描述符。Android PGV 输入上限为 64 MiB。

```powershell
python -B build_android_guest.py --image .\Image --ramdisk .\ramdisk --bootconfig .\bootconfig --dtc C:\path\to\dtc.exe --out .\piano-android.pgv
powershell -NoProfile -ExecutionPolicy Bypass -File .\Driver-Live\Run-PianoGunyahRmProbe.ps1 -GuestPacket .\piano-android.pgv -ResultPath .\Android.json
```

驱动的完成状态只表示 Gunyah 生命周期完成。实际 Android 启动仍需从串口确认 init 的后续阶段。如果串口报告内核 panic，驱动会把结果标为失败并继续清理。Windows 桌面模式依赖客体完成系统分区挂载，再由 Android 显示栈向 VirtIO GPU 提交图像。

## VirtIO 虚拟磁盘和显示预览

Windows 驱动用独立的读写共享内存承载 VirtIO 队列和数据，启动 RAM 仍走 Gunyah LEND。VirtIO PCI 使用 Gunyah doorbell 送中断。Windows 文件后端接受普通本地 `.raw` 文件。组盘工具在新建的稀疏文件内写入 GPT 和客体分区数据。参考 [DroidVM 的 Gunyah ARM64 后端](https://github.com/Droid-VM/crosvm/blob/droidvm/hypervisor/src/gunyah/aarch64.rs)和 [VirtIO 1.2 规范](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)。

- 128 MiB 裸机客体完成 VirtIO 写入、刷新和读回。两只 parcel 都成功回收。
- 真实 AOSP ARM64 内核从 VirtIO PCI 枚举出 `vda`，读到 GPT 并打开了 `/dev/block/vda10`。这次实机探测用的 `super` 是空白占位分区，日志在 `BlockTest/Android-PartitionProbe.serial.txt`。
- 正式的 `Piano-Android.raw` 已组装。离线比对了启动、vbmeta、super 和 userdata 内容，校验了 GPT 主表、备份表和 Android 动态分区元数据。校验输出在 `Disk-Verification.txt`。
- 2D VirtIO GPU 后端和 DPI 感知的 Windows 观察窗口已构建。加载测试驱动需要 Windows 提权。桌面和设置 APK 启动结果以 ADB 与窗口记录为准。

`Start-WSA.ps1` 启动窗口。运行目录的 `WSA.disk` 指向现有 Android 虚拟磁盘，也可以用 `-Disk` 指定另一份本地 `.raw`。`-Capture` 同时保留 VirtIO 画面、串口和宿主清理记录。Windows 需要为本地测试驱动提权。

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\Start-WSA.ps1
```

### 操作 Android

- 点击画面可定位鼠标和键盘焦点。直接模式将左键点击、拖动映射到客体触屏。右键执行 Android 返回。
- `捕获鼠标` 启用 Android 的相对鼠标、鼠标按键和滚轮。按 `Esc` 释放指针。
- 触摸屏支持多个触点。工具栏可发送返回、主屏幕和最近任务。
- 输入层复用 Android 自带的 `uinput`，通过宿主本机 `127.0.0.1:15555` 和现有 VirtIO vsock 与客体通信。当前输入路径面向允许调试 shell 提权的 AOSP userdebug 客体。
- 关闭窗口会请求 Android 正常关机。测试驱动清理 Gunyah 资源与 Windows 服务后退出。

WSA 通过独立的 ADB 服务端口 `15037` 调试。要在另一个终端检查客体启动或应用状态，可以使用：

```powershell
.\Platform-Tools\adb.exe -P 15037 -s 127.0.0.1:15555 shell getprop sys.boot_completed
```

窗口的间距资源直接取自 MIT 许可的 [Microsoft WSL Settings](https://github.com/microsoft/WSL/blob/master/src/windows/wslsettings/Styles/Thickness.xaml)。许可随程序放在 `LICENSE.WslUi.txt`。Android 注入使用 [AOSP uinput 命令](https://android.googlesource.com/platform/frameworks/base/+/HEAD/cmds/uinput/)。


### Windows 应用快捷方式

在 Android 客体运行时执行 `New-WSAAppShortcuts.ps1`，它将 `cmd package list packages -3` 与 scrcpy 的可启动应用列表取交集。桌面只会添加第三方应用的快捷方式。`Open-WSAApp.ps1` 复用当前客体的本地 ADB 会话。若客体尚未启动，它用 `Start-WSA.ps1 -Background` 运行同样的 Gunyah 虚拟机。正式使用的窗口由原生 ARM64 scrcpy 5.1 发行版提供，每个应用使用独立的 Android 虚拟显示，Windows 窗口拖动后通过 `--flex-display` 改变应用显示分辨率。

### 原版 WSA 设置与虚拟机资源

`Start-WSA.ps1` 在检测到 `Runtime-Smp` 和双核启动包时默认使用 2 vCPU，也可用 `-CpuCount 1` 或 `-CpuCount 2` 指定。使用 `-MemoryMiB` 可以覆盖本次启动的原版设置。安装重新签名的 ARM64 测试包后，从桌面的「适用于 Android™ 的 Windows 子系统」打开原版界面，入口为 `GunyahWsa.Settings_bgk233ebtk6yp!SettingsApp`。在 Advanced settings 的 Memory and performance 中修改内存，下一次启动通过 WinRT 读取 `VMMemoryAllocation`。旧版 Runtime-Smp 使用固定容量的包。当前 Vulkan 测试配置按请求容量分配，无法满足时报告失败，不自动改成更小的容量。使用 `-ShowPlan` 可以在当前 Windows 权限下查看所选启动包。

原版 **Turn off** 通过包内 `IWsaClient` 提请 Gunyah 关闭 Android 客体。客户端通过本机 ADB 启动 Android 正常关机，并等待驱动卸载。As needed 模式下，后台客体在 10 分钟没有 Android 应用窗口后通过同一流程关机。Developer mode 控制额外的本机 ADB 端口 `127.0.0.1:58526`。已实测两个端口同时连接。

`Sync-WSASettingsApps.ps1` 将当前客体的第三方应用、版本与已有图标发布给原版 Settings Broker。运行期间，启动器会在应用清单变化后刷新目录。原版应用菜单中的「强制停止」通过 `IWsaClient` 传入 Android 包名，客户端确认它是已安装的第三方应用后才执行。

`Build-WSASettingsPackage.ps1` 构建本地重签的独立设置包。它从 `%USERPROFILE%\.wsa-gunyah\Runtime.txt` 读取 Android 运行目录。安装后只保留这个 WSA 包，Windows 会自动将 `wsa:` 和 `wsa-client:` 交给它。协议处理器支持 Android Files、开发者选项、隐私仪表板、开源许可和第三方应用详情。Files 使用独立的虚拟显示，Android 系统设置使用主屏镜像窗口。

`Install-WSAApk.ps1` 从本机安装包读取原版 `PackageVerificationEnforced` 选项，并在安装前通过 Windows AMSI 验证 APK。使用 `-ValidateOnly` 仅执行验证。通过应用详情页仍可使用 Android 自带的应用管理动作。

本机通过 Microsoft Store 签名的 ARM64 2407.40000.4.0 包打开原版 SettingsApp。使用 512 KiB 最小物理段的驱动，2 vCPU、4096 MiB 的客体已经完成启动。ADB 报告两个 CPU 在线，`ro.boot.ddr_size=4096MB`，`MemTotal=4007320 kB`。2560 MiB 的启动包继续提供回退。原版 Turn off 已验证完成 Gunyah 资源回收。记录位于预览目录的 `Validation/Original-Settings` 和 `Validation/Hardware-2C4G/LargeDMA`。

原 32 MiB DMA 池在多窗口时曾报告 `swiotlb buffer is full`。使用 `--large-dma` 的 128 MiB 池和扩容后的 2D 图形资源上限，已实测 Markor、Files 和 Android 应用详情同时渲染。启动器在找到 `Runtime-LargeDMA` 与对应启动包时会优先使用该组合。客体仍使用 SwiftShader 软件渲染。

用 `Test-WSAGraphics.ps1 -RendererDirectory <原版 WSA 2407.40000.4.0 ARM64 解包目录>` 测试宿主 gfxstream。原版 Windows 渲染器通过 Direct3D 12 选中 Adreno 830。

实验性 VirtIO GPU 3D 从 Gunyah 启动前共享的 DMA parcel 尾部划出 16 MiB。Windows 驱动将这段页映射给运行渲染器的进程，客体通过 PCI BAR2 使用同一段地址空间。已在 128 MiB ARM64 裸机客体上验证 capset 3、共享 ASG 环、命令转发、渲染器围栏回调及 Vulkan 1.3 版本请求。参考 [DroidVM 的动态 GuestAccept 流程](https://github.com/Droid-VM/crosvm/commit/1c40f4fa5c56a8dce8e332d7fb720283ee0bb44f)和 [gfxstream 渲染器接口](https://github.com/google/gfxstream/blob/main/host/include/gfxstream/virtio-gpu-gfxstream-renderer.h)。

```powershell
python -B .\build.py --gpu-instance --out .\GpuDriver
python -B .\test_virtio_block.py --gpu-3d --dtc C:\path\to\dtc.exe --out .\GpuFixture
.\GpuDriver\Run-PianoGunyahRmProbe.ps1 -GuestPacket .\GpuFixture\GpuFixture.pgv -Disk .\GpuFixture\GpuFixture.raw -DiskReadOnly -RendererDirectory C:\path\to\original-wsa-arm64 -VerifyGpu3d
```

使用 `build_android_guest.py --gpu-arena` 构建的 Android 测试包会在 Linux 入口处将受限 DMA 池裁剪到实际前缀。Gunyah RM 启动时仍看到完整的 DMA parcel。当前宿主 3D 后端实现 ASG 命令环，应用图形资源、合成与 scanout 仍需验证。常规 WSA 启动仍选择既有的 2D 测试配置。

Android 17 Cuttlefish 会用版本 0 读取 Vulkan capset。桥接器为版本 0 和 1 返回同一份 ASG v1 能力数据，并支持 DRM 合成器使用的无 capset 上下文和带客体 backing 的单层线性 2D 缓冲。裸机测试覆盖两个 capset 版本、线性缓冲上传、共享 ASG 命令、围栏和 Vulkan 1.3 响应。

实机测试从 `Android.raw` 的可写副本启动。ADB 读到 `sys.boot_completed=1`，SurfaceFlinger 报告 ANGLE 正通过 Direct3D 12 使用 Adreno 830。宿主的 `vulkan_dzn.dll` 在开机动画提交渲染命令后崩溃。Markor 安装成功并进入主 Activity，随后渲染线程因 `EGL_NOT_INITIALIZED` 退出。单独用 Qualcomm 原生 Vulkan 可以枚举 Adreno 830，但 WSA gfxstream 初始化时找不到 ColorBuffer 所需的内存类型。共享命令环已经验证，应用持续呈现和独立窗口的零拷贝仍需验证。实机记录位于 `Validation/VirtIO3D/Android-26` 和 `Validation/VirtIO3D/GpuBridge-13`。

### Qualcomm 原生 Vulkan

ARM64 验证版以 [gfxstream d13e5bf](https://github.com/google/gfxstream/tree/d13e5bf96b75fd98e2c42a4c269cc86cde543bfb) 为基准。在其源码目录应用本项目的 [Windows 补丁](gfxstream-gunyah-windows.patch)，用 ARM64 MSVC ABI 工具链和 Windows SDK 运行 CMake，构建 `gfxstream_backend` 目标。补丁为 ASG ring blob 提供 Gunyah 已共享的 BAR 页，并允许无法导出的 Android 原生缓冲走 gfxstream 的 staging 路径。测试驱动把 Android 的线性 `RESOURCE_CREATE_3D` 同步登记为宿主 ColorBuffer，同时保留原有的客体 backing。

本机驱动 32.0.141.403 能分配、绑定和渲染普通 RGBA8 Vulkan 图像，64×64 和 800×480 的 GPU 清屏像素读回通过。该 ICD 未公布 `VK_KHR_external_memory_win32` 或 `VK_EXT_external_memory_host`。DroidVM 的 Android 宿主走 AHardwareBuffer / DMA-BUF，Windows 上的测试走普通 Vulkan 图像和 staging。参考 [DroidVM 的 ColorBuffer 分配](https://github.com/Droid-VM/gfxstream/blob/droidvm/host/vulkan/vk_common_operations.cpp)。

修正了早期探针漏设图像用途及将设备布局当成紧密 RGBA 的问题。按 [Vulkan 图像用途要求](https://docs.vulkan.org/refpages/latest/refpages/source/VkCopyImageToMemoryInfo.html) 在格式查询和创建时加入 VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT，并按[复制标志的约定](https://docs.vulkan.org/refpages/latest/refpages/source/VkHostImageCopyFlagBits.html) 使用 flags=0。GPU 完成清屏与传输后，使用 TRANSFER_SRC_OPTIMAL 回读。两种 tiling 各测 5 个尺寸、每个尺寸各测紧密行与额外 13 像素行距，20 组纯色整帧及边界检查均通过。早期 optimal 失败结论已撤回。该 API 会复制像素，运行时未把它用于直显。用 Convert-WSAExternalMemory.ps1 从探针日志生成报告，摘要见 ZeroCopy-Status-20261222.json。

下面的环境变量只作用于当前测试进程。用同一个启动器可以换成启用 GPU arena 的 Android 启动包和可写的 `Android.raw` 副本。

```powershell
$env:ANDROID_EMU_VK_LOADER_PATH = Join-Path ([Environment]::SystemDirectory) 'vulkan-1.dll'
$env:VK_LOADER_DRIVERS_SELECT = 'qcvk_icd_arm64x.json'
.\GpuDriver\Run-PianoGunyahRmProbe.ps1 -GuestPacket .\GpuFixture\GpuFixture.pgv -Disk .\GpuFixture\GpuFixture.raw -DiskReadOnly -RendererDirectory C:\path\to\gfxstream-arm64 -UpstreamRenderer -VerifyGpu3d
```

原生 ICD 实测通过 120 字节 Vulkan capset、线性 ColorBuffer 创建与释放、共享命令环、围栏和 Vulkan 1.3 版本往返。第一轮 Android 实测到达 `sys.boot_completed=1`，SurfaceFlinger 报告 ANGLE、Vulkan 1.3 和 Adreno 830。Markor 进入主 Activity，宿主报告找不到对应的 ColorBuffer。加入资源登记后，裸机测试继续通过。Android 仍会请求 1–2 MiB 的非 ASG Vulkan 映射，当前桥接器返回错误，SurfaceFlinger 也在导入 800×480 AHardwareBuffer 时报告 `EGL_BAD_PARAMETER` 并退出。Markor 尚无稳定画面。记录位于 `Validation/VirtIO3D/NativeColorBuffer`、`GpuBridge-17`、`Android-29` 和 `Android-30`。

在同一磁盘副本上用 2 vCPU、2560 MiB 和 800×480 的 SwiftShader 配置运行 Markor。应用通过 ADB 两次截图确认可见。引导页左右翻动各 10 次，`dumpsys gfxinfo` 记录 390 帧、52.31% 卡顿帧和 77 ms 的第 95 百分位帧时间。操作和原始数据位于 `Validation/VirtIO3D/Android-32-Software`。

单独验证了 Windows 驱动共享的 BAR 页能用作中转。裸机 Gunyah 客体生成 24 张不同的 800×480 RGBA 图像，宿主经 CPU 中转上传原生 Adreno Vulkan 图像，等待围栏后读回 BAR。客体逐像素验证全部通过。宿主测得双向内存复制、Vulkan 提交及围栏等待的中位耗时为 10.74 ms，第 95 百分位为 17.27 ms。该测试使用独立裸机包，Android 的非零 blob 映射、同步和 AHardwareBuffer 呈现仍需集成。源码和记录位于 `Validation/VirtIO3D/ColorBuffer-Staging`。

后续的 Android 验证版用 `--large-gpu-arena` 为 Vulkan 缓冲和 ASG 命令环提供 64 MiB BAR。客体测试将 2 MiB 源缓冲的后一半提交给 Adreno，等待围栏后逐字验证 1 MiB 读回。裸机测试 `--gpu-3d --gpu-transfer` 另外验证了客体 backing 与渲染器 ColorBuffer 的像素往返。记录位于 `Validation/VirtIO3D/Android-37/GuestVkStaging2.txt` 和 `GpuBridge-22/Guest.serial.txt`。

Android 实验可用进程变量 `GFXSTREAM_GUNYAH_STAGED_AHB=1` 启用 RGBA8 和 BGRA8 的 AHardwareBuffer 中转。gfxstream 在宿主分配普通 Vulkan 图像并按行复制。常规 WSA 使用的启动包无需此参数。

实机的 64 MiB BAR 试验用 2 vCPU、2048 MiB，较大的客体 RAM 配置在当前 Windows 启动里出现物理分配不足。Android 的 SurfaceFlinger 能保持运行，Markor 进入引导页并提交帧。ADB 截图和 Windows scanout 缓冲读回均为黑屏。`GFXSTREAM_GUNYAH_TRACE_PIXELS=1` 记录到合成使用的 ColorBuffer 已在发布前只含黑色 RGB。记录见 `Validation/VirtIO3D/Android-40` 和 `Android-41`。

### Android 客体 VirtIO GPU DMA 读回

Gunyah 的 VirtIO PCI 设备使用受限 DMA 内存池。Android 6.12.74 的 VirtIO GPU 驱动在主机完成 `TRANSFER_FROM_HOST_3D` 后直接通知围栏，客体 CPU 读到的仍是原来的页。修复需在发出完成通知前将 DMA 中转页同步回客体页，并保留不在局部读回矩形内的像素。参考 [Linux 上游修复 598c1c3e](https://github.com/torvalds/linux/commit/598c1c3e895590f845e04455d5580ea28ffde666)。

[Android 6.12.74 回移补丁](virtio-gpu-android16-dma-readback.patch) 针对 AOSP 提交 `3ec022196c4e`。用当前 Cuttlefish 4 KiB 内核和虚拟设备模块的配置重新构建 `virtio-gpu.ko`，保留 `CONFIG_DRM_VIRTIO_GPU_KMS=y` 和 GKI 的动态影子调用栈配置。替换测试启动包的 initramfs 中的 `lib/modules/virtio-gpu.ko` 后，从同一 Android 虚拟磁盘副本启动。

独立的生产者和消费者进程共享 128×64 RGBA8 AHardwareBuffer。旧模块在两个进程的 GPU 端均读到 `64,128,191,255`，CPU 端均读到 `0,0,0,0`。修补后的模块让两个进程的 CPU 和 GPU 均成功读到 `64,128,191,255`。客体的 VirtIO 命令、SWIOTLB 及读回记录位于 `Validation/VirtIO3D/Android-42` 和 `Android-44-DmaReadback`。

### Markor 的 Vulkan 呈现与帧时间

测试以 2 vCPU、2048 MiB、800×480 和 64 MiB GPU BAR 启动同一虚拟磁盘副本。在 Android 测试客体设置 `debug.hwui.renderer=skiavk` 后，Markor 的引导页能在 ADB 和 Windows scanout 中显示。默认 Skia OpenGL 配置仍会黑屏。

在宿主测试进程使用 `GFXSTREAM_GUNYAH_CACHE_COLORBUFFER_READBACK=1`，可为没有外部内存能力的 Windows Vulkan 渲染器保留完整上传的 RGBA8 / BGRA8 内容。像素在 Vulkan 围栏完成后缓存。合成写入目标、图像布局交接和资源释放会清除对应缓存。Android 和 Windows 的截图抽样比对了 96,000 个像素，RGB 全部一致。同一块 AHardwareBuffer 连续写入四种颜色，客体 CPU 与 GPU 每次都读回了对应帧的颜色。

两组分别运行三次 Markor 引导页的 20 次滑动。在相同的 GPU blob 配置下，关闭 ColorBuffer 缓存的第 95 百分位帧时间为 150、150、133 ms，打开缓存时为 105、93、93 ms。合成用 AHardwareBuffer 的宿主上传平均由 13.22 ms 降到 3.59 ms。发布后的宿主复制仍约 13 ms，呈现围栏等待约 11 ms。实机记录见 `Validation/VirtIO3D/Android-46-GpuProfile` 和 `Android-47-ColorBufferCache`。

本机还可以通过 Windows 多媒体定时器接口把当前渲染进程的定时器精度请求为 1 ms。桥接器只在实验性的 AHardwareBuffer 中转模式启动该请求，并随渲染会话释放。单独开启该请求后，宿主呈现围栏平均由 11.10 ms 降到 1.60 ms，缓冲发布由 13.23 ms 降到 2.24 ms。参考 [Windows timeBeginPeriod](https://learn.microsoft.com/en-us/windows/win32/api/timeapi/nf-timeapi-timebeginperiod)。

用集成定时器请求的 ARM64 验证版再次运行同一组测试，关闭临时性能打点和 blob 分段比较实验。第 95 百分位帧时间为 48、53、53 ms，卡顿帧比例为 49.16%、46.63%、57.24%。复测通过双进程硬件缓冲、同一缓冲四次换色，以及 96,000 个 Android 与 Windows scanout 像素的 RGB 比对。切回 Skia OpenGL 仍复现黑屏，随后将测试客体恢复为 Skia Vulkan。记录见 `Validation/VirtIO3D/Android-48-RendererTimer` 和 `Android-49-ScopedRendererTimer`。

### 从 WSA 启动 Vulkan 客体

在 WSA 运行目录放置 `WSA.vulkan.disk`，内容是一份 Android 虚拟磁盘副本的路径，支持相对路径。在同一目录的 `Runtime-Vulkan` 放置 `build.py --gpu-instance` 的 ARM64 驱动和脚本、上述启用 64 MiB GPU BAR 且包含 DMA 读回修复的 `Android-2C-2048.pgv`，以及 `Renderer\gfxstream_backend.dll`。运行 `Build-WSA.ps1` 更新显示和 ADB 桥。Settings MSIX 使用本目录的 `Invoke-WSAClient.ps1` 来查询并停止 GPU 客体。可用 `Start-WSA.ps1 -ShowPlan` 查看启动包、磁盘路径和内存配置。

Vulkan 测试配置为 2 vCPU 和 2048 MiB。SettingsApp 中另存的内存值在启动计划中列出，测试仍使用已验证的启动包。Windows 通过 Explorer 的桌面实例启动宿主渲染进程，并照常请求提权，避免 Settings MSIX 的 DLL 查找环境影响 ARM64 gfxstream 加载。Android 启动后，后台脚本通过 ADB 设置 Skia Vulkan。应用启动入口等到该设置生效后才创建窗口。

在小米平板 8 Pro 上，原版 SettingsApp 显示 Calculator 和 Markor 两个第三方应用，应用详情、强制停止和关机通过既有链接及 COM 接口。Calculator 和 Markor 可分别显示在独立窗口。未限制分辨率时，虚拟显示放大到 1814×1280 会导致 Android 图形缓冲分配失败。Vulkan 预览将虚拟显示的宽和高各限制为 1280 像素，实测 Calculator 从 640×480 调到 1280×1280 后仍正常显示，Markor 的独立窗口同时保持打开。Windows 侧使用 D3D11VA 解码，客体到 Windows 窗口仍通过 scrcpy 的视频流。验证记录位于 `Validation/Vulkan-Integration`。

### Vulkan 独立窗口的吞吐和帧时间

本机使用同一份 Android 磁盘副本和 2 vCPU、2048 MiB 配置，以 800×480 的 Android 设置页运行 20 次往返滑动。旧版 ADB 链路连续读回 2 MiB 的吞吐中位数为 0.081 MiB/s。实验驱动在 VirtIO vsock 握手中公布现有的 32 KiB 接收缓冲容量，旧桥在该驱动上测得 0.122 MiB/s。宿主桥改为有数据时连续转发、空闲时逐步延长等待，组合后中位数达到 0.811 MiB/s。以 532,219 字节非周期数据进行双向传输，往返内容一致。参考 [VirtIO 1.3 的 vsock 流量控制](https://docs.oasis-open.org/virtio/virtio/v1.3/virtio-v1.3.html)。

Windows 窗口按每秒日志计算的 FPS 中位数从 13 升到 16，scrcpy 显示端在 17 个样本里累计跳过 48 帧，新版在 16 个样本里跳过 8 帧。新版客体关闭采集时的整帧 P95 为 73 ms，启用 scrcpy 后为 113 ms，仅在客体内用 `screenrecord` 录制时为 121 ms。对应的客体 GPU P95 为 1、5、1 ms。帧分析显示等待主要发生在渲染线程排队和取得图形缓冲。客体本地录屏也复现额外开销，当前窗口仍使用 Android 的软件 H.264 编码器 `c2.android.avc.encoder`。滚动期间，客体内存压力累计最多增加约 37 ms，CPU 压力累计增加约 6 秒。每种采集方式各测一轮，原始记录位于 `Validation/Vulkan-Performance`。

### 无编码 Vulkan 应用窗口

`WSA.vulkan.direct` 每行写一个启用实验窗口的第三方 Android 包名，例如 `net.gsantner.markor`。将 `Build-WSA.ps1` 生成的 `WsaDirectWindow.exe` 和配置，以及 `Build-WSADirectGuest.ps1` 生成的 `DirectDisplay.jar` 和 `libwsadirect.so` 放到 WSA 运行目录的 `DirectWindow`。客体构建需要带框架接口的 Android 17 编译 JAR、D8 和客体的 ARM64 `libandroid.so`、`libc.so`。宿主 GPU 运行目录须使用本分支的渲染桥与 `WsaDirectFrame.cs`，它们随 `build.py --gpu-instance` 的构建输出提供。

客体为每个应用创建带 ImageReader 的可调整虚拟显示。客体在 acquire fence 完成后，通过 DRM PRIME 导入 AHardwareBuffer 并取得已有的 VirtIO GPU 资源 ID。每帧只通过 GPU 命令传递资源 ID 和尺寸，gfxstream 读取同一 ColorBuffer 并填入 Windows 进程之间共享的帧缓冲。Windows 窗口读取该缓冲并转换为 WPF 使用的通道顺序。客体收到命令完成围栏后才归还该帧。窗口改变客户区大小时，客体替换缓冲并调整同一显示器。参考 [DroidVM 的 gfxstream ColorBuffer 管理](https://github.com/Droid-VM/gfxstream/blob/droidvm/host/vulkan/vk_common_operations.cpp) 和 [Android ImageReader](https://developer.android.com/reference/android/media/ImageReader)。

本机测试中，Markor 和 Calculator 分别在客体显示 7、8 出画。Windows 鼠标点击 Calculator 的 7 后，客体在该窗口里显示 7。Markor 与 Android 截图抽样 13,482 个像素，其中 13,448 个一致。该实验路径省去了 Android 的 H.264 编码，仍经过宿主 Vulkan 读回、共享内存和 WPF 提交。独立窗口实现接通了鼠标点击、拖动与滚轮，键盘与输入法仍待接入。

以 2 vCPU、2048 MiB 启动 Android 虚拟盘副本，在 Markor 中打开 450 行测试文档，每轮执行 20 次往返滑动。Windows 面板和客体虚拟显示报告 120 Hz。窗口列统计每秒提交给 WPF 的新帧，客体帧时间取 `dumpsys gfxinfo`。第三轮保留虚拟显示与 ImageReader，通过资源 ID 探测模式关闭宿主读回。

| 测试 | 客体交付缓冲率中位数 | Windows 新帧率中位数 | Android 帧时间 P95 | Android GPU P95 |
| --- | ---: | ---: | ---: | ---: |
| 640×548 | 13.8/s | 13.8 fps | 109 ms | 2 ms |
| 900×632 | 14.9/s | 13.0 fps | 97 ms | 3 ms |
| 640×548，关闭宿主读回 | 16.7/s | 无窗口 | 85 ms | 2 ms |

原始日志和截图位于 Validation/Direct-Vulkan。120 Hz 模式正常，Markor 滚动时实际交付的新帧远低于 120 fps。关闭宿主读回后的对照也显示客体渲染与缓冲交付已经是限制。

### 当前 Windows 原生窗口显示路径

当前测试分支默认启用线性 RGBA ColorBuffer。Windows Qualcomm Vulkan ICD 没有 VK_KHR_external_memory_win32、VK_EXT_external_memory_host、DMA-BUF 或 AHardwareBuffer 外部导入，所以 Android AHardwareBuffer 到 Windows Vulkan 设备之间仍有一次 CPU 行复制。producer-window 命中时，符合条件的线性生产图像会直接交给独立窗口，跳过这次 CPU 行复制。窗口交换链同尺寸时使用 vkCmdCopyImage，缩放时使用 vkCmdBlitImage。这条链路减少了 Android H.264、WPF 软件帧缓冲和重复 staging，但跨设备的端到端零拷贝仍未成立。

WsaDirectWindow 使用客户区的物理像素尺寸，支持 240 到 4096 的边长范围、奇数分辨率、拖动缩放、最小化暂停和恢复。宿主单测覆盖了 875x616、3200x2136、4096x2160 到 2048x1080，以及 4096x4096 到 1664x1664。普通尺寸在桌面采样中约 120 次可见变化/秒，4096x4096 全帧上传受 CPU 行复制限制约 106 次可见变化/秒。测试输出保存在 Validation/DisplayPerf-20261221/Final-PreDeploy、Queue-Window 和 Stable-Visible-4096.desktop.json。

曾试验多帧 Vulkan 提交在途。Qualcomm 驱动在反复交换链重建和 4096x2160 切换中出现 VK_TIMEOUT，该实现没有留在运行目录，当前安装版已回到稳定的线性 ColorBuffer 版本。Before-Pipeline-20261221-194214 保存了回滚前文件，Installed-Stable.json 是当前安装文件的清单，PipelineAttempt-RolledBack.json 只记录未部署的实验版本。

### 独立窗口的生产设备直显测试

在测试分支中，默认启动方式继续使用线性 ColorBuffer。加上 `-Background -ProducerWindow` 后，Windows 可以直接使用生成图像的 Vulkan 设备、图形队列和交换链。第一次成功显示一个资源后才会对它启用直显。AHardwareBuffer 在提交完成后交出线性图像，Android 原生缓冲区在释放围栏完成后交出渲染图像。窗口接收实际的资源编号之后才提交画面。只有具备 Win32 呈现能力的独占图形队列和匹配的 RGBA8 或 BGRA8 资源可以进入直显路径。

每个窗口在提交、缩放、换设备和销毁时持有对应的队列锁。下一次写入和图像释放会先撤销借用。读取像素、其他合成路径和不兼容的呈现请求仍可回到普通 ColorBuffer。窗口最终仍需执行一次 GPU 复制或缩放。AHardwareBuffer 的最优布局到线性布局传输、Android 原生缓冲区的备用读回和跨设备的应用合成都可能产生额外开销。这里的零 CPU 复制仅指符合条件的生产设备图像交给独立窗口这一段。

#### 构建和验证

1. 从固定版本 gfxstream d13e5bf96b75fd98e2c42a4c269cc86cde543bfb 开始，应用 `gfxstream-gunyah-windows.patch` 后构建 ARM64 Release。将生产版 DLL 放在 `Runtime-Vulkan\Renderer-Producer\gfxstream_backend.dll`，同目录放置 `Watch-WSAProducerBoot.ps1`。将本分支的 `Start-WSA.ps1` 另存为 WSA 运行目录下的 `Start-WSAProducer.ps1`。原启动入口和 Renderer 目录保持原样。
2. 只在独立的测试源码副本上再应用 `gfxstream-producer-probe.patch` 并重新编译。该 DLL 给宿主测试程序提供独立 Vulkan 实例、设备、围栏和变化的测试画面。禁止把探针版放入客体运行目录。先用 `Test-WSAPresent.ps1 -Renderer <探针DLL> -FrameCount 120 -Sizes 875x616 -OutputDirectory <测试目录>` 生成测试程序。用 ARM64 工具链编译 `MeasureDesktop.cpp`，再运行 `Measure-WSAProducer.ps1 -TestRenderer <探针DLL> -ProbeAssembly <测试目录>\Test-WSAPresent.exe -DesktopSampler <MeasureDesktop.exe> -OutputDirectory <新采样目录>`。加 `-Copy` 测试旧的行复制，加 `-Optimal` 模拟原生图像布局。采样期间窗口应无遮挡。每次使用不同的输出目录。
3. `Test-WSAExternalMemory.c` 需要 Vulkan-Headers 1.4.321 和 Windows SDK。使用 ARM64 clang-cl 的 C17 模式编译，运行时仅为当前进程指定 `VK_DRIVER_FILES`，每次选择一个 Qualcomm ICD。报告含设备扩展、入口点和图像校验结果。
4. `Test-WSAProducerGuest.ps1` 默认只检查计划。确认旧客体退出后，在普通用户桌面运行 `Test-WSAProducerGuest.ps1 -Run`，由启动器请求一次 UAC。测试固定使用 2 核、6144 MiB、128 MiB DMA 池、64 MiB GPU BAR 和 `Validation\VirtIO3D\Android-21\Android-test.raw`。已有实例占用时停止测试，不替换当前客体。若启动未完成，查阅对应 Runs 目录下的 ProducerBoot.log 和 Android.live-serial.txt。启动时仅轮询状态与串口，不读取主屏像素。
5. 运行时检查 ADB 15037、目标 127.0.0.1:15555、Skia Vulkan 和 Android 启动完成标志。沿用已有 Markor 测试文档，在 875×616、1295×989 和 875×616 间切换。检查 `Markor-Producer.json`、每组的 `producer.log` 和桌面采样。GPU.log 中的 `WSA producer present` 是直显命中记录，`WSA fallback present` 包含首次呈现。计数按线程抽样，单次日志不能证明全程直显。虚拟屏刷新率、Android 发布频率、Windows 提交频率和桌面画面变化率需分别报告。

## AOSP ARM64 实机记录

使用 [AOSP Cuttlefish ARM64 构建 16102939](https://ci.android.com/builds/submitted/16102939/aosp_cf_arm64_only_phone-userdebug/latest) 的 boot、init_boot 和 vendor_boot。测试选用正常启动、A 槽和 vendor ramdisk 自带的 `cf.f2fs.hctr2` fstab。Android 17 用户空间的第一阶段 init 找到 fstab，随后等待块设备上的 `super`、`metadata` 和 A 槽 AVB 分区。系统盘尚未接入，init 等待设备超时后触发 panic。Windows 正确报告运行失败，RM 完成 reset、回收 2 GiB 和释放 VMID。证据见预览包 `Results/Android-FirstStage.serial.txt` 和同名 JSON。

参考 [DroidVM 的 Gunyah ARM64 后端](https://github.com/Droid-VM/crosvm/blob/droidvm/hypervisor/src/gunyah/aarch64.rs)、[AOSP 的 Android bootconfig 规范](https://source.android.com/docs/core/architecture/bootloader/implementing-bootconfig)及 [Linux bootconfig 文档](https://docs.kernel.org/admin-guide/bootconfig.html)。

## Cuttlefish 图形验证

测试使用 AOSP CI 构建 16102939 的 ARM64 Cuttlefish，保留其 A 槽和签名分区。对应的 [Cuttlefish-16102939.bootconfig](Cuttlefish-16102939.bootconfig) 设置本机 VirtIO PCI 总线、模拟串口、软件渲染及测试镜像内自带的 HAL。Gatekeeper 和 KeyMint 使用客体内的 Cuttlefish 测试实现，宿主无需提供这些 HAL。该配置中的 AVB 摘要与这一个构建绑定。

1 GiB 图形客体已挂载 Android 系统盘并输出开机动画。1.5 GiB 配置在框架预优化时耗尽了客体 RAM。2.5 GiB 配置运行到包管理器，ADB 在客体内读到 `/data` 可用空间 7.6 GiB。驱动将物理相邻的 2 MiB 段归并，并通过 `MEM_APPEND` 分批提交大的 RM 内存 parcel。

`--cuttlefish-console` 用于测试 Cuttlefish 的 HVC 设备。OEM Lock 端口提供固定的客体锁定状态，Android 17 在 `/dev/hvc18` 提供传感器控制，并从 `/dev/hvc19` 接收事件。本后端报告空的虚拟传感器列表。组盘工具在新建的 `.raw` 中保留 `frp` 分区，供 Android 的 PersistentDataBlockService 初始化。`--fresh-userdata` 为首次启动预留空白 `userdata`，系统与 AVB 文件沿用同一个 AOSP 构建。启动结果以 `sys.boot_completed`、ADB 活动记录和客体实际提交的窗口画面为准。

加入 Android 17 的传感器通道和 `frp` 分区后，使用全新的 `userdata` 启动到 Launcher3。ADB 确认 `sys.boot_completed=1`，并以 `Status: ok` 打开 `com.android.settings/.homepage.SettingsHomepageActivity`。同一轮的 Windows VirtIO 帧与 ADB 记录保存在预览目录的 `Runs/20261218-011831-074-cuttlefish`。

### v4 实机直显复测

在测试分支中用 `Start-WSAProducer.ps1 -Background -ProducerWindow -CpuCount 2 -MemoryMiB 6144` 启动 `Validation/VirtIO3D/Android-21/Android-test.raw` 副本，DMA 池保持 128 MiB。ADB `127.0.0.1:15555` 在线，`sys.boot_completed=1`，SurfaceFlinger 为 120 Hz，Markor 原生 Vulkan 窗口正常创建。`875x616` 的 8 秒滚动得到 Android 74.23/s、Windows 74.30/s、Janky 32/784，95th 18 ms。`1294x989` 的 12 秒滚动得到 Android 73.56/s、Windows 73.29/s、Janky 145/1140，95th 25 ms。详细记录在 `C:/Users/GUF296/Desktop/WSA/Validation/ZeroCopy-Producer/real-run-20261221-215804.md`。

v4 的 `StagedImagePool` 已覆盖真实 AHardwareBuffer 路径。实测池未命中在 264 次后保持，命中数继续增加到 6410，`GPU live allocations` 约 50 个，未再出现按帧增长或 `VK_ERROR_OUT_OF_HOST_MEMORY`。日志记录到 27 次生产设备直显，只有首次 fallback，后续为 `source=linear`。这条链路取消 Windows 端 CPU 全帧行复制，但 Qualcomm ICD 没有 Win32、host、FD、DMA-BUF 或 AHardwareBuffer 外部内存导入，交换链仍需一次同设备 GPU copy 或 blit，仍不能称为跨设备端到端零拷贝。Markor 实际滚动约 72 至 74 fps，显示模式已为 120 Hz，剩余限制在客体合成和 vCPU 调度。


### Tier5 分配器与 DMA 测试

连续分配先从 32 MiB 降到 2 MiB。余量改用分块 MDL，最小块为 64 KiB。在把内存交给 Gunyah 前，分别清理连续分配的段和 MDL 映射，并将总长度与请求容量核对。Get-WSARamLayout.ps1 解析 0x52414D4B 的清理字节数与段数，以及 0x52414D42 的批次数。Test-WSARamPlan.ps1 的 36,864 个组合覆盖两类分配和混合分配。离线测试只检查规划逻辑，不能代替 SCM 分配和 Android 开机测试。测试使用 2 vCPU、6144 MiB、384 MiB 受限 DMA 池和 64 MiB GPU BAR，磁盘限于 Android-test.raw。

### 按需读回的独立窗口测试

此实验只装在隔离的显示测试目录。先在上游 gfxstream 源码应用 gfxstream-gunyah-windows.patch，再应用 gfxstream-optimal-window.patch。正常测试 DLL 到此为止。生成合成图案的测量 DLL 还需依次应用 gfxstream-producer-probe.patch 和 gfxstream-optimal-probe.patch，它只能用于宿主测量。两个构建的可执行代码不同。验证原生接口的 Test-WSAExternalMemory.ps1 支持 -Attachments，用 Vulkan 时间戳测量绘制到同尺寸目标或缩放目标的 GPU 时间，另记 CPU 侧从提交到围栏返回的时间。

显示测试使用 -OptimalWindow，固定在 -ProducerWindow -ReuseProducerWindow -TestDisplayDma 下。它单独选择 Boot/Host-Optimal 和 Boot/Renderer-Optimal。不加该参数仍走原有路径。图像仅限已确认窗口请求、显式外部释放至 GENERAL 且可读回的 RGBA8 AHB。客体 Vulkan 协议保持原状。生产设备的 GPU 写入完成后，直接把最优布局图像借给同设备窗口。正常显示跳过 optimal 到 linear 的整帧复制，送入交换链仍需要 GPU copy 或 blit。截图、其他消费者取像素或资源回收需要保留画面时才按实际行距读回。在图像重用、解绑与销毁前撤销借用。未命中条件时使用原有线性路径。

用 Test-WSAPresent.ps1 -OptimalProbe -RotateBuffers -RotationCount 4 验证缓冲轮换、回读、行距、回收和缩放。Measure-WSAProducer.ps1 -Deferred 通过桌面采样检查实际变化的帧。两者都使用合成测量 DLL。在本次 13 段尺寸序列中，1,456 帧含一次首次回退，52 次主动像素校验和首次回退共触发 53 次读回。池化前后的私有内存增量分别为 2,436.66 MiB 和 832.55 MiB。宿主映射缓冲区的空闲池上限为 192 MiB。生产设备的空闲池初始为 128 MiB，命中大图直显后按尺寸增长，单设备最高 384 MiB。内存占用仍随交换链重建增长。早期压力测试曾超时一次。4K 八缓冲超过单段 384 MiB 增长限制，四缓冲通过。窗口稳定后 5 秒桌面采样约 119.5 至 119.9 次变化每秒，含频繁缩放和刻意触发读回时可更低。

Build-WSARuntime.ps1 -OptimalWindowTest 只用于独立验证目录。此构建的 WsaClient.exe 无参数打开 Markor 加载窗口，使用固定测试副本及 2 核、6144 MiB、384 MiB DMA。Test-WSAOptimalWindow.ps1 离线校验启动参数和活动客体匹配。测试入口不注册协议。普通用户冷启动仍调用 Start-WSADmaTest.ps1 并请求一次 UAC。常规构建不含此测试入口。正式打包不使用 -OptimalWindowTest。

### 6 GiB 内存交接与独立启动窗口

在测试分支上，Tier5 已完成一次真实启动尝试。记录 20261222-120537-287 使用 2 核、6144 MiB 和 Android-test.raw，驱动清理了 6,442,450,944 字节缓存，内存分成 18,427 段。SCM 在第 11,730 段返回 0xC0000186，原始返回值为 -2。此前已交接 4793.125 MiB。vCPU 执行次数为 0，驱动报告回收成功，无隔离。前几次失败的物理地址和段号不同，分散程度对交接结果的影响仍待实测。

Tier6 只放入独立测试目录 Host-Optimal。先尝试自然对齐的连续分配，随后用最多 8 秒搜索跨越对齐边界的连续页。剩余容量用分块 MDL 补齐，配置为 6144 MiB 时只请求 6144 MiB。Test-WSARamPlan.ps1 的 61,440 个组合覆盖 2、6 和 16 GiB。Test-WSARamLayout.ps1 回放新旧记录和 5 组不一致的跟踪数据。离线测试不能证明设备能交接这些容量。Invoke-WSAOptimalDiagnosis.ps1 默认只启动一台 6 GiB 客体。只有明确选用 -Separate2GiBTest 才会在 6 GiB 客体未执行、SCM 交接出错且已完整回收后进行一次独立的 2 GiB 测试，不写回设置。

独立 WsaClient.exe 已在读取包资源前检查包身份。Test-WSAStandaloneLoading.cs 用空操作验证未打包客户端能打开和关闭真实加载窗口。启动错误直接读取对应请求的 Android.json。仅在 SCM 交接失败、vCPU 未执行、回收成功且无隔离时提示内存已回收。

### Tier6 实机诊断

测试日期为 2026-12-22。测试分支为 piano/gunyah-uefi-test。原版 Android.raw、设备分区及已安装的 WSA 运行环境均保持原状。测试只使用 Validation/VirtIO3D/Android-21/Android-test.raw。此次独立客户端仍通过 PowerShell 启动宿主，冷启动仍需 UAC。新版未替换已安装的包或协议处理器。

#### 启动与内存交接

Tier6 用一次提权完成两轮测试。第一轮 20261222-122221-285 申请并清理完整的 6144 MiB。物理段从 Tier5 的 18,427 减为 16,925，实际交接至 4746.625 MiB 时在第 10,592 段返回 0xC0000186，原始值为 -2。vCPU 未执行。驱动已回收，Quarantined 为 false。两轮运行的物理布局不同，不能据此判定固定上限或确定失败原因。连续页搜索消耗了约 8 秒，后续仍需减少搜索时间和内存分散程度。

第二轮 20261222-122244-758 为用户明确授权的单独诊断，未写回 2 GiB 选项。2 核、2048 MiB、384 MiB 受限 DMA 池、64 MiB GPU BAR。共 2480 个物理段。共 1324 次连续页分配，其中 1076 次的起始地址没有对齐至 64 KiB。ADB 确认系统开机完成，SurfaceFlinger 正常运行，HWUI 为 skiavk，VirtIO GPU 使用 Qualcomm Adreno 830。Windows 主机未重启。

#### 独立窗口与启动时间

旧版 DirectDisplay.jar 只接受 4 个参数。向它传入第 5 个参数会触发 IllegalArgumentException 并在首帧之前退出。新构建在 JAR 内声明启动组件能力。旧版由 Windows 发送原有启动命令，新版在客体显示就绪时直接启动组件。两种方式均通过原生窗口测试。Android 活动命令的输出改为逐行转发，防止 Status 和 FRAMES 混入同一行。客户端在未打包时跳过包资源读取。缓存、组件和第三方应用检查合并至一次 ADB 请求。

在同一台运行的客体上，旧版和新版命令行客户端交错测试各 3 次，使用同一套显示助手。查询中位数从 261 ms 降到 143 ms，启动到原生首帧中位数从 1476 ms 降到 1398 ms。带加载窗口的新版客户端热启动 3 次为 1640、1886、1666 ms。强制停止 Markor 后冷启动应用 3 次为 2752、2011、2027 ms，首次有助手缓存未命中。上述计时均不包含虚拟机开机。首帧只代表窗口已显示图像。

Markor 与 Calculator 分别运行在 Android 显示 16 和 17。重复打开 Markor 复用已有窗口。强制停止 Calculator 后，Markor 窗口仍然正常，随后强制停止并重开 Markor 也通过。

#### Markor 滚动

三次测试使用同一编译版客户端、原生 AImageReader 和 Windows 窗口拖动事件。每次缩放均经 Android 显示模式核验。桌面变化率由 DXGI 采样计算，可能受采样位置、合成和时序影响，不能当作面板物理刷新率。

| 客体分辨率 | 显示模式 | Android 发布/秒 | Windows 提交/秒 | 桌面采到变化/秒 | 卡顿帧占比 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 875×617 | 120 Hz | 107.71 | 107.72 | 85.24 | 5.25% |
| 1295×989 | 120 Hz | 85.98 | 85.83 | 67.58 | 19.72% |
| 1920×1080 | 120 Hz | 62.67 | 62.67 | 51.37 | 38.48% |

3 组共记录 2695 次异步释放围栏，未发生同步回退或提交失败。渲染日志抽样记录了 80 条 source=optimal，未见 VK_TIMEOUT 或生产图像读回失败。该路径省去符合条件的最终显示图像从 optimal 到 linear 的复制。Android 其他 AHB 交接仍然发生映射内存传输。送入交换链仍需 GPU copy 或 blit，端到端零拷贝和稳定 120 帧均未达成。

1080p 最后 120 帧的 SyncQueued 到 SyncStart 中位数为 10.97 ms，IssueDrawCommandsStart 到 SwapBuffers 为 12.92 ms。两者只描述流水线中的时间段，不能相加推算帧率。含缩放的 13.25 秒中，Android 记录 CPU 等待压力 6.658 秒、内存等待压力 0 秒，结束时可用内存 722 MiB。单独对 RenderEngine 和 RenderThread 采集 12 秒 CPU 时钟样本，2407 个有效样本、0 丢失。包含 AddressSpaceStream::readFully 的样本分别占总样本 50.48% 和 38.51%。其中 RenderEngine 的 vkGetFenceStatus 占总样本 31.62%，RenderThread 的 vkQueueWaitIdle 占 22.97%。这些是嵌套调用栈采样占比，不能当作整帧耗时。优先检查提交、围栏导出和响应等待。

在测试客体中暂时停止反复崩溃重启的虚拟 RIL 和 Thread HAL，OpenThread 守护进程随即自动重启。未写入持久配置。1080p 不采集桌面时，窗口提交由 64.28 变为 66.12 次/秒，单次差异无法证明有效优化。

反复开关、调整窗口期间共记录 63 次交换链创建，宿主进程跟踪到的私有内存最大为 3950 MiB。此现象仍待排查，不能单凭私有内存判断泄漏来源。最终 WsaCli /shutdown 用时 7.566 秒，Android 串口记录 Power down，驱动返回 Done 和 0x00000000，清理成功，无隔离项。宿主进程、ADB 桥和测试驱动均已退出。

分项测量见 ZeroCopy-Status-20261222.json。使用 measure_wsa_frame_stages.py 读取对应测试目录下的 frames.txt。

### ExternalSync 隔离实验

在不替换稳定 DLL 的前提下，Build-WSASharedRenderer.ps1 新增 `-ExternalSync`，给 gfxstream 编译加入 `GFXSTREAM_UNSTABLE_VULKAN_EXTERNAL_SYNC=1`。隔离 DLL 启动日志确认 VulkanExternalSync 已启用，virtio-gpu capset 的 externalSync 字段也随之打开。该能力针对 guest fence 句柄传递，不能改变 Qualcomm ICD 的内存导入能力。

Adreno 830 的公开设备扩展仍未提供 `VK_KHR_external_memory_fd`、DMA-BUF 或 Android Hardware Buffer。ICD 虽然导出了 `vkGetMemoryFdKHR`，对普通未导出的分配直接调用返回 `VK_ERROR_OUT_OF_HOST_MEMORY`，设备入口仍为空。因而目前仍不能证明 AHardwareBuffer 能直接作为 Windows swapchain 的同一分配。宿主仍采用同设备 GPU copy/blit，避免 CPU 全帧复制。

一次真实 2 GiB 客体的 ExternalSync 对照已准备好，UAC 请求在测试机上被取消，未启动客体，稳定 Renderer-Optimal 已恢复原 SHA。该版本没有写入原始 Android.raw，也没有改本机分区。

### Tier6 端到端零拷贝继续迭代

2026-12-22 追加了 SurfaceFlinger 缓存代次和本地围栏等待优化。缓存代次保存在宿主 AHB lease 上，只有生产者提交了新代次才执行 vkCopyMemoryToImageEXT。SurfaceFlinger 的队列空闲请求优先等待宿主已提交 fence 的 DeviceOpWaitable，非 SurfaceFlinger 设备仍保留原生 vkQueueWaitIdle 回退。新增 Build-WSAAhbRenderer.ps1 作为隔离构建入口，不替换稳定 Renderer，不写入原始 Android.raw。

| 配置 | Android 提交 | Windows 窗口 | 桌面新画面 | 备注 |
| --- | ---: | ---: | ---: | --- |
| 2 vCPU，875×617 | 118.54/s | 118.53/s | 78.63/s | janky 0.28% |
| 2 vCPU，1295×989 | 111.91/s | 112.18/s | 88.68/s | janky 2.75% |
| 2 vCPU，1920×1080 | 102.42/s | 103.09/s | 82.03/s | janky 7.50% |
| 4 vCPU，1920×1080 | 90.89/s | 90.74/s | 69.73/s | janky 17.13%，性能回退 |

2 vCPU 的 875×617 内部窗口帧计数接近 120 Hz，桌面采样受 Windows 合成与缩放影响约 79 帧/秒。分辨率增大后客体合成和围栏等待仍是主要限制。4 vCPU 在本机 2 GiB 客体上反而降低吞吐，当前不作为默认配置。

最新隔离 Renderer 的 SHA-256 为 F3F55F183566DD8A1C6CC9873C6AA7F1BC22EA1478D5044B681DEC29D3AE1B2E。测试运行 20261222-180735-779 使用 Android-test.raw，4 vCPU 对照运行 20261222-181048-967 同样使用该副本。稳定 Renderer 和原始 Android.raw 未修改。本轮仍未实现端到端零拷贝，原因是 Qualcomm ICD 没有可用的 DMA-BUF、Win32 或 AHardwareBuffer 外部内存导入，SurfaceFlinger 到宿主交换链仍有跨设备 GPU 拷贝。

可复现全量构建已在同一 d13e5bf 源码上完成，补丁链包含 gfxstream-sf-idle.patch，输出 SHA-256 为 02DE195D6B80D93342E53898D5B4CE7D6EAA8C17EFACF4444AFB78E1A2E28BF6。当前运行客体仍使用已实测的隔离 DLL F3F55F183566DD8A1C6CC9873C6AA7F1BC22EA1478D5044B681DEC29D3AE1B2E。两份构建的五个修改源文件逐字一致，二进制差异来自独立构建产物。
