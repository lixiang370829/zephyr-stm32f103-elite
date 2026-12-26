# STM32F103ZET6（正点原子精英 V1.4）六工程编译、烧录与调试指令手册

本文档汇总当前工作区 `/home/lixiang/zephyrproject` 下全部 6 个独立 Zephyr 工程的**完整编译、清理、内存分析、烧录与单步调试指令**，适用于 **WSL2 (Ubuntu 24.04) + Zephyr v4.5.0 + Zephyr SDK 1.0.1 + ST-Link V2** 环境。

---

## 1. 工程总览与实测资源占用

目标芯片：**STM32F103ZET6**（512 KB Flash / 64 KB SRAM），Zephyr 基准板型：**`waveshare_open103z`**（外设差异通过各工程内的 `boards/waveshare_open103z.overlay` 覆盖，不改动 `zephyr/` 主干源码）。

| 工程路径 | 功能说明 | 用到的开发板外设与引脚 | 实测 Flash 占用 (`text+data`) | 实测 RAM 占用 (`data+bss`) | `zephyr.bin` / `zephyr.elf` |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `apps/blinky` | 基础点灯 + 串口打印 | `DS0` (`PB5`)、`USART1` (`PA9`/`PA10`) | `20,044 B` (`3.82%`) | `4,214 B` (`6.42%`) | `20 KB` / `485 KB` |
| `apps/oled_ssd1306` | 0.96 寸 128×64 OLED 字符帧缓冲显示 | `P4` 4 线 SPI OLED (`PC0`/`PC1`/`PD6`/`PD3`/`PG15`)、`DS0` (`PB5`) | `44,924 B` (`8.57%`) | `8,766 B` (`13.37%`) | `44 KB` / `687 KB` |
| `apps/dino_game` | 类 Google 小恐龙跑酷游戏 + 蜂鸣器音效 | `P4` 4 线 SPI OLED、`KEY0` (`PE4`)、`BEEP` (`PB8`)、`DS0` (`PB5`)、`DS1` (`PE5`) | `33,996 B` (`6.48%`) | `6,994 B` (`10.67%`) | `34 KB` / `709 KB` |
| `apps/lvgl_oled` | **LVGL 9.6.0** 单色双页面仪表盘与按键交互 | `P4` 4 线 SPI OLED、`KEY0` (`PE4`)、`KEY1` (`PE3`)、`DS0` (`PB5`)、`DS1` (`PE5`) | `284,040 B` (`54.18%`) | `34,984 B` (`53.38%`) | `278 KB` / `3.8 MB` |
| `apps/w25q128_littlefs` | **W25Q128 (16 MiB)** SPI Flash + **LittleFS 2.11** 文件系统与串口 Shell | `SPI2` W25Q128 (`PB12`/`PB13`/`PB14`/`PB15`)、`KEY0` (`PE4`)、`KEY1` (`PE3`)、`DS0` (`PB5`)、`DS1` (`PE5`)、`USART1` (`PA9`/`PA10`) | `105,308 B` (`20.09%`) | `33,276 B` (`50.78%`) | `103 KB` / `2.5 MB` |
| `apps/png_oled_lfs` | **W25Q128 LittleFS + 自研流式 128×64 PNG/DEFLATE 解码 + OLED 显示 + 串口传图** | `SPI2` W25Q128、`P4` 4 线 SPI OLED、`KEY0` (`PE4`)、`KEY1` (`PE3`)、`DS0` (`PB5`)、`DS1` (`PE5`)、`USART1` | `97,788 B` (`18.65%`) | `50,120 B` (`76.48%`) | `96 KB` / `2.2 MB` |

> 说明：6 个工程的 `prj.conf` 均已开启 `CONFIG_STM32_ENABLE_DEBUG_SLEEP_STOP=y`，保证 `WFI` 休眠期间 SWD 调试不断连；每个工程目录内均配有独立 `.clangd` 实现零报错代码跳转。

---

## 2. 前置准备（每次新开终端与重插调试器时）

### 2.1 Windows 端挂载 ST-Link V2（管理员 PowerShell）

仅在**重启电脑或重新插拔 ST-Link V2 后**执行一次：

```powershell
# 查看 ST-Link V2 (0483:3748) 当前 BUSID（例如 1-7）
usbipd list

# 若 STATE 为 "Not shared"，先绑定一次（需管理员权限）
usbipd bind --busid 1-7

# 挂载到 WSL2
usbipd attach --wsl --busid 1-7
```

### 2.2 WSL2 端激活开发环境与确认调试器

在 WSL2 终端中执行：

```bash
cd /home/lixiang/zephyrproject
source /home/lixiang/zephyrproject/.venv/bin/activate
export ZEPHYR_SDK_INSTALL_DIR=/home/lixiang/zephyrproject/zephyr-sdk-1.0.1

# 确认 ST-Link V2 已透传到 WSL2（应看到 ID 0483:3748 STMicroelectronics ST-LINK/V2）
lsusb
```

> **提示**：下文所有 `west` 指令均默认已在 `/home/lixiang/zephyrproject` 目录下执行过上述环境激活命令。

---

## 3. 工程一：`apps/blinky`（红灯闪烁 + 串口日志）

- **源码目录**：`/home/lixiang/zephyrproject/apps/blinky`
- **构建目录**：`/home/lixiang/zephyrproject/apps/blinky/build`
- **现象**：红灯 `DS0 (PB5)` 每 1 秒翻转一次，同时 `USART1 (PA9/PA10, 115200 8N1)` 每秒输出 `LED state: ON/OFF`。

### 3.1 编译与清理

```bash
# 首次全量清理编译（同时生成 compile_commands.json 供 clangd/IDE 跳转）
west build -p always -b waveshare_open103z apps/blinky -d apps/blinky/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译（修改 src/main.c、prj.conf 或 .overlay 后）
west build -d apps/blinky/build

# 仅清理中间目标文件（保留 CMake 缓存）
west build -d apps/blinky/build -t clean

# 彻底删除构建目录
rm -rf apps/blinky/build
```

### 3.2 配置与内存分析

```bash
# 交互式 Kconfig 配置界面（menuconfig）
west build -d apps/blinky/build -t menuconfig

# 查看 ELF 分段体积
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/blinky/build/zephyr/zephyr.elf

# 查看 ROM (Flash) / RAM 详细模块占比报告
west build -d apps/blinky/build -t rom_report
west build -d apps/blinky/build -t ram_report
```

### 3.3 烧录与调试

```bash
# 标准烧录（OpenOCD + ST-Link V2，自动擦除并写入 zephyr.hex 后复位运行）
west flash -d apps/blinky/build

# 异常情况（例如芯片此前刷入了关闭休眠调试的固件）下在硬件复位时强行接管烧录
west flash -d apps/blinky/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"

# 启动 OpenOCD + GDB 交互式单步调试（自动下载程序并停在入口）
west debug -d apps/blinky/build

# 仅附加调试正在运行的固件（不重新擦写 Flash）
west attach -d apps/blinky/build
```

---

## 4. 工程二：`apps/oled_ssd1306`（0.96 寸 SSD1306 OLED 4 线 SPI 示例）

- **源码目录**：`/home/lixiang/zephyrproject/apps/oled_ssd1306`
- **构建目录**：`/home/lixiang/zephyrproject/apps/oled_ssd1306/build`
- **硬件检查**：正点原子 0.96 寸 OLED 模块插在板载左下角 **`P4 (OLED/CAMERA)`** 排母（左对齐 `GND`/`V3.3`），且模块背面 **`BS1=0, BS2=0`**（4 线 SPI 模式：`SCLK=PC0`、`SDIN=PC1`、`CS=PD6`、`DC=PD3`、`RST=PG15`）。
- **现象**：OLED 显示 4 行文本（含每秒递增 `Count`），红灯 `DS0 (PB5)` 每秒闪烁一次。

### 4.1 编译与清理

```bash
# 首次全量清理编译（含 compile_commands.json）
west build -p always -b waveshare_open103z apps/oled_ssd1306 -d apps/oled_ssd1306/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译
west build -d apps/oled_ssd1306/build

# 清理中间目标文件 / 彻底清空构建目录
west build -d apps/oled_ssd1306/build -t clean
rm -rf apps/oled_ssd1306/build
```

### 4.2 配置与内存分析

```bash
# 交互式 Kconfig 配置（如调整 CFB 字体或堆大小）
west build -d apps/oled_ssd1306/build -t menuconfig

# 查看 ELF 分段体积与 ROM/RAM 报告
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/oled_ssd1306/build/zephyr/zephyr.elf
west build -d apps/oled_ssd1306/build -t rom_report
west build -d apps/oled_ssd1306/build -t ram_report
```

### 4.3 烧录与调试

```bash
# 标准烧录
west flash -d apps/oled_ssd1306/build

# 硬件复位下强行接管烧录（仅在常规连接失败时使用）
west flash -d apps/oled_ssd1306/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"

# GDB 单步调试（自动下载并停在复位入口）
west debug -d apps/oled_ssd1306/build

# 附加调试正在运行的固件
west attach -d apps/oled_ssd1306/build
```

---

## 5. 工程三：`apps/dino_game`（小恐龙跑酷游戏 + KEY0 + 蜂鸣器音效）

- **源码目录**：`/home/lixiang/zephyrproject/apps/dino_game`
- **构建目录**：`/home/lixiang/zephyrproject/apps/dino_game/build`
- **硬件与交互**：
  - OLED：`P4` 4 线 SPI（128×64，30 FPS 直接帧缓冲刷新）
  - 按键：**`KEY0 (PE4)`** 外部中断起跳 / 开始 / 重开
  - 蜂鸣器：**`BEEP (PB8)`** 非阻塞工作队列音效（起跳单音 / 每 100 分双音 / Game Over 三连音）
  - LED：绿灯 `DS1 (PE5)` 起跳与里程碑短闪；红灯 `DS0 (PB5)` Game Over 闪烁；串口 `USART1` 输出每局结束分数。

### 5.1 编译与清理

```bash
# 首次全量清理编译（含 compile_commands.json）
west build -p always -b waveshare_open103z apps/dino_game -d apps/dino_game/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译
west build -d apps/dino_game/build

# 清理中间目标文件 / 彻底清空构建目录
west build -d apps/dino_game/build -t clean
rm -rf apps/dino_game/build
```

### 5.2 配置与内存分析

```bash
# 交互式 Kconfig 配置
west build -d apps/dino_game/build -t menuconfig

# 查看 ELF 分段体积与 ROM/RAM 报告
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/dino_game/build/zephyr/zephyr.elf
west build -d apps/dino_game/build -t rom_report
west build -d apps/dino_game/build -t ram_report
```

### 5.3 烧录与调试

```bash
# 标准烧录
west flash -d apps/dino_game/build

# 硬件复位下强行接管烧录（仅在常规连接失败时使用）
west flash -d apps/dino_game/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"

# GDB 单步调试（自动下载并停在复位入口）
west debug -d apps/dino_game/build

# 附加调试正在运行的固件
west attach -d apps/dino_game/build
```

---

## 6. 工程四：`apps/lvgl_oled`（LVGL 9.6.0 单色 OLED 图形界面）

- **源码目录**：`/home/lixiang/zephyrproject/apps/lvgl_oled`
- **构建目录**：`/home/lixiang/zephyrproject/apps/lvgl_oled/build`
- **硬件与交互**：
  - OLED：`P4` 4 线 SPI（128×64，LVGL 1-bit 单色格式 `LV_COLOR_FORMAT_I1` + 单色主题 `LV_USE_THEME_MONO`）
  - **`KEY0 (PE4)`**：在「页面 1：系统仪表盘（标题 + 进度条 + 运行时间）」与「页面 2：交互计数器卡片」之间切换
  - **`KEY1 (PE3)`**：递增计数器数值并翻转绿灯 `DS1 (PE5)` 状态
  - **`DS0 (PB5)`**：1 秒心跳闪烁

### 6.1 首次前置：拉取官方 `lvgl` 模块（仅新环境需执行一次）

若在新克隆的精简工作区中尚未拉取 `lvgl` 模块，需先将其加入 West 过滤器并更新：

```bash
west config manifest.project-filter -- "-.*,+hal_stm32,+cmsis,+cmsis_6,+picolibc,+lvgl"
west update --narrow -o=--depth=1 lvgl
```

### 6.2 编译与清理

```bash
# 首次全量清理编译（含 compile_commands.json，约 548 个目标）
west build -p always -b waveshare_open103z apps/lvgl_oled -d apps/lvgl_oled/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译
west build -d apps/lvgl_oled/build

# 清理中间目标文件 / 彻底清空构建目录
west build -d apps/lvgl_oled/build -t clean
rm -rf apps/lvgl_oled/build
```

> **重要内存配置说明**：LVGL 9.6.0 对象池在 STM32F103ZET6（64 KB SRAM）上**不可低于 16 KB**（本工程已设为 `CONFIG_LV_Z_MEM_POOL_SIZE=24576`，占总 RAM 的 `53.38%`）。若设置过小（如 8 KB），`lv_label_set_text` 分配失败返回 `NULL` 会导致界面卡死无刷新。

### 6.3 配置与内存分析

```bash
# 交互式 Kconfig 配置（裁剪 LVGL 控件、字体、内存池）
west build -d apps/lvgl_oled/build -t menuconfig

# 查看 ELF 分段体积与 ROM/RAM 报告
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/lvgl_oled/build/zephyr/zephyr.elf
west build -d apps/lvgl_oled/build -t rom_report
west build -d apps/lvgl_oled/build -t ram_report
```

### 6.4 烧录与调试

```bash
# 标准烧录（约 284 KB，耗时约 14 秒）
west flash -d apps/lvgl_oled/build

# 硬件复位下强行接管烧录（仅在常规连接失败时使用）
west flash -d apps/lvgl_oled/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"

# GDB 单步调试（自动下载并停在复位入口）
west debug -d apps/lvgl_oled/build

# 附加调试正在运行的固件（例如验证 lvgl_flush_cb_mono 是否周期触发）
west attach -d apps/lvgl_oled/build
```

---

## 7. 工程五：`apps/w25q128_littlefs`（W25Q128 16 MiB SPI Flash + LittleFS 2.11）

- **源码目录**：`/home/lixiang/zephyrproject/apps/w25q128_littlefs`
- **构建目录**：`/home/lixiang/zephyrproject/apps/w25q128_littlefs/build`
- **硬件与交互**：
  - **板载 SPI Flash (`U8: W25Q128`)**：`SPI2` 硬件总线（`CS=PB12` 软件 GPIO 片选、`SCK=PB13`、`MISO=PB14`、`MOSI=PB15`，`9 MHz`）；已覆盖底板默认 `pinctrl-0` 移除硬件 `spi2_nss_master_pb12`，使 `PB12` 正常作为 `cs-gpios` 使用。整片 `16 MiB`（`4096 × 4 KiB`）挂载到 `/lfs`。
  - **上电自动自检**：探测 JEDEC ID（实测 `0xEF 0x40 0x18` Winbond W25Q128）与页布局，挂载 `/lfs`（未格式化时自动格式化超级块），递增持久化 `/lfs/boot_count.bin`、追加 `/lfs/boot.log`、执行 512 字节 `/lfs/selftest.bin` 写入/同步/回读校验并列出目录。
  - **LED / 按键**：`DS0 (PB5)` 500 ms 慢闪表示正常、100 ms 快闪表示异常；`DS1 (PE5)` 读写活动闪烁；`KEY0 (PE4)` 向 `/lfs/key_events.log` 追加事件记录；`KEY1 (PE3)` 触发读写校验与容量/目录打印。
  - **串口交互 Shell（`USART1: PA9/PA10, 115200 8N1`）**：支持 `lfs_demo info` / `lfs_demo test` / `lfs_demo format`、`fs ls /lfs` / `fs read` / `fs write` / `fs statvfs /lfs` 及 `flash page_info spi-nor-flash@0`。

### 7.1 首次前置：拉取官方 `littlefs` 模块（仅新环境需执行一次）

若在新克隆的精简工作区中尚未拉取 `littlefs` 模块，需先将其加入 West 过滤器并更新：

```bash
west config manifest.project-filter -- "-.*,+hal_stm32,+cmsis,+cmsis_6,+picolibc,+lvgl,+littlefs"
west update littlefs --fetch-opt=--depth=1
```

### 7.2 编译与清理

```bash
# 首次全量清理编译（含 compile_commands.json，约 211 个目标）
west build -p always -b waveshare_open103z apps/w25q128_littlefs -d apps/w25q128_littlefs/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译
west build -d apps/w25q128_littlefs/build

# 清理中间目标文件 / 彻底清空构建目录
west build -d apps/w25q128_littlefs/build -t clean
rm -rf apps/w25q128_littlefs/build
```

> **重要配置说明**：本工程开启了 `CONFIG_SPI_NOR_SFDP_RUNTIME=y`，运行时自动通过 JESD216 SFDP 表读取容量与擦除指令，兼容 Winbond W25Q128FV/JV 及常见国产 128 Mbit 兼容 SPI NOR 芯片；同时 `CONFIG_FS_LITTLEFS_CACHE_SIZE=256` 与 `.overlay` 中 `cache-size = <256>` 保持一致，避免打开文件时 LittleFS 缓存堆不足。

### 7.3 配置与内存分析

```bash
# 交互式 Kconfig 配置（调整 SPI NOR、LittleFS 缓存或 Shell 选项）
west build -d apps/w25q128_littlefs/build -t menuconfig

# 查看 ELF 分段体积与 ROM/RAM 报告
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/w25q128_littlefs/build/zephyr/zephyr.elf
west build -d apps/w25q128_littlefs/build -t rom_report
west build -d apps/w25q128_littlefs/build -t ram_report
```

### 7.4 烧录与调试

```bash
# 标准烧录（约 105 KB，耗时约 6 秒）
west flash -d apps/w25q128_littlefs/build

# 硬件复位下强行接管烧录（仅在常规连接失败时使用）
west flash -d apps/w25q128_littlefs/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"

# GDB 单步调试（自动下载并停在复位入口）
west debug -d apps/w25q128_littlefs/build

# 附加调试正在运行的固件（可在 GDB 中执行 p g_lfs_status 查看 JEDEC ID、boot_count 与剩余块数）
west attach -d apps/w25q128_littlefs/build
```

---

## 8. 工程六：`apps/png_oled_lfs`（W25Q128 LittleFS + 流式 128×64 PNG 解码 + OLED 显示）

- **源码目录**：`/home/lixiang/zephyrproject/apps/png_oled_lfs`
- **构建目录**：`/home/lixiang/zephyrproject/apps/png_oled_lfs/build`
- **核心架构与硬件交互**：
  - **自研纯 C 流式 PNG+DEFLATE 解码器**（`src/png_decoder.c/.h`）：零 `malloc`（静态工作区 `35,888 B`，含完整 32 KiB RFC 1950/1951 滑动窗口），支持无压缩 / 固定 Huffman / 动态 Huffman、多 `IDAT` 块、Adler-32 校验、5 种 PNG 行滤波以及灰度(0)/RGB(2)/PLTE(3)/Gray+Alpha(4)/RGBA(6)（1/2/4/8-bit），固定分辨率 `128×64`，逐行直接输出至 1024 B SSD1306 帧缓冲（实测从 W25Q128 读取并解码耗时约 `40 ms`）。
  - **双通道存图**：
    - 首次发现 `/lfs` 中无 `.png` 文件时，自动将内置 3 张 `128×64` 示例 PNG（`assets/01_zephyr.png`、`02_gradient.png`、`03_palette.png`）写入 W25Q128 LittleFS 并解码显示。
    - 配套 PC 端串口上传工具 `tools/upload_png.py`（Base64 分块 + CRC32 校验，已关闭 RTS/DTR 避免触发 CH340G ISP 电路），可随时上传任意 `128×64` PNG 到 `/lfs`。
  - **防回弹状态机按键与指示灯**：`KEY0 (PE4)` 切换 `/lfs` 下一张 PNG、`KEY1 (PE3)` 切换渲染模式（`BAYER4x4` / `THRESHOLD` / `INVERT`）、`DS0 (PB5)` 500 ms 正常心跳 / 100 ms 异常快闪、`DS1 (PE5)` 解码与存储活动指示。
  - **串口 Shell（`USART1: PA9/PA10, 115200 8N1`）**：支持 `png list`、`png show <name.png>`、`png mode <threshold|bayer|invert>`、`png seed`、`png info`、`fs ls /lfs`、`fs rm /lfs/<name.png>`。

### 8.1 编译与清理

```bash
# 首次全量清理编译（含 compile_commands.json，约 220 个目标）
west build -p always -b waveshare_open103z apps/png_oled_lfs -d apps/png_oled_lfs/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译
west build -d apps/png_oled_lfs/build

# 清理中间目标文件 / 彻底清空构建目录
west build -d apps/png_oled_lfs/build -t clean
rm -rf apps/png_oled_lfs/build
```

> **SRAM 优化说明**：为在 64 KB SRAM 内完整容纳 32 KiB DEFLATE 滑动窗口，本工程采用 `CONFIG_LOG_MODE_MINIMAL=y`、`CONFIG_HEAP_MEM_POOL_SIZE=0` 并精简了 Shell 缓冲，最终总 RAM 仅 `50,120 B`（`76.48%`），保留约 `15.4 KB` 余量。

### 8.2 配置与内存分析

```bash
# 交互式 Kconfig 配置
west build -d apps/png_oled_lfs/build -t menuconfig

# 查看 ELF 分段体积与 ROM/RAM 报告
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/png_oled_lfs/build/zephyr/zephyr.elf
west build -d apps/png_oled_lfs/build -t rom_report
west build -d apps/png_oled_lfs/build -t ram_report
```

### 8.3 烧录、调试与 PC 串口上传 PNG

```bash
# 标准烧录（约 98 KB，耗时约 5.3 秒）
west flash -d apps/png_oled_lfs/build

# 硬件复位下强行接管烧录（仅在常规连接失败时使用）
west flash -d apps/png_oled_lfs/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"

# GDB 单步调试 / 附加调试（可执行 p g_png_status 查看 JEDEC ID、当前图片、解码耗时与点亮像素数）
west debug -d apps/png_oled_lfs/build
west attach -d apps/png_oled_lfs/build

# 通过 USB_232 串口上传 128x64 PNG 到 W25Q128 LittleFS（Windows 将 /dev/ttyUSB0 换为 COMx）
python3 apps/png_oled_lfs/tools/upload_png.py /dev/ttyUSB0 my_128x64.png

# 将任意尺寸图片自动缩放为 128x64 灰度 PNG 后上传（需安装 pillow）
python3 apps/png_oled_lfs/tools/upload_png.py /dev/ttyUSB0 photo.png --resize --name photo.png
```

> **正点原子 CH340G 一键下载电路提示**：若插着 `USB_232` 并用串口助手打开串口时发现复位后停在 `0x1FFFF020`（系统 ISP Bootloader），请取消串口助手的 `RTS` 勾选并确认板载 `BOOT0` 跳帽短接在 `GND`。

---

## 9. 调试进阶与 IDE 多工程切换指南

### 9.1 命令行 GDB 高频调试指令

执行 `west debug -d apps/<工程名>/build` 进入 `(gdb)` 后：

```gdb
b main                  # 在 main 入口打硬件断点（STM32F103 共 6 个硬件断点）
b lvgl_flush_cb_mono    # 在 LVGL 单色刷屏回调打断点（apps/lvgl_oled）
b update_game           # 在指定函数打断点（apps/dino_game 游戏逻辑）
b src/main.c:210        # 按源码行号打断点
info breakpoints        # 查看所有断点
d 1                     # 删除 1 号断点
c                       # 继续全速运行（continue）
n                       # 单步步过（next，不进入函数内部）
s                       # 单步步入（step，进入函数内部）
finish                  # 执行完当前函数并返回上层
bt                      # 查看当前调用栈（backtrace）
p g.score               # 打印变量或结构体字段值（apps/dino_game）
p g_lfs_status          # 打印 W25Q128 JEDEC ID 与 LittleFS 挂载/自检状态（apps/w25q128_littlefs）
p g_png_status          # 打印 PNG 解码耗时、当前图片与 OLED 点亮像素数（apps/png_oled_lfs）
p/x *(uint32_t*)0x40010C0C   # 直接读取外设寄存器（例：GPIOB->ODR）
monitor reset halt      # 复位芯片并停在复位向量
monitor reset run       # 复位并脱离暂停全速运行
q                       # 退出 GDB
```

### 9.2 分离模式调试（OpenOCD Server + 独立 GDB 客户端）

如需在独立终端监控 OpenOCD 日志（端口 `3333` GDB / `4444` Telnet / `6333` TCL）：

```bash
# 终端 1：启动 OpenOCD Debug Server（<app> 可选 blinky / oled_ssd1306 / dino_game / lvgl_oled / w25q128_littlefs / png_oled_lfs）
west debugserver -d apps/<app>/build

# 终端 2：手动启动 Zephyr SDK 1.0.1 内置 GDB 连接
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb \
  apps/<app>/build/zephyr/zephyr.elf \
  -ex "target extended-remote :3333" \
  -ex "monitor reset halt"
```

### 9.3 串口日志与 Shell 交互（`USART1: PA9/PA10`，`115200 8N1`）

确认板载 `P3` 跳帽短接并插上 `USB_232`（CH340G）：
- **Windows 端（推荐）**：直接用串口助手（SSCOM / XCOM / MobaXterm）打开 `USB-SERIAL CH340 (COMx)`，波特率 `115200 8N1`。
- **WSL2 端**（若已通过 `usbipd attach` 透传 CH340 设备 `1a86:7523`）：
  ```bash
  source /home/lixiang/zephyrproject/.venv/bin/activate
  python3 -m serial.tools.miniterm /dev/ttyUSB0 115200
  # 按 Ctrl+] 退出
  ```

### 9.4 Antigravity IDE / VS Code 多工程调试与 `clangd` 自动索引

- **切换 F5 调试目标**：编辑 `/home/lixiang/zephyrproject/.vscode/launch.json`，将 `executable` 指向目标工程即可（也可在 `configurations` 数组中同时保留多组配置通过下拉框切换）：
  - `blinky`：`"executable": "${workspaceFolder}/apps/blinky/build/zephyr/zephyr.elf"`
  - `oled_ssd1306`：`"executable": "${workspaceFolder}/apps/oled_ssd1306/build/zephyr/zephyr.elf"`
  - `dino_game`：`"executable": "${workspaceFolder}/apps/dino_game/build/zephyr/zephyr.elf"`
  - `lvgl_oled`：`"executable": "${workspaceFolder}/apps/lvgl_oled/build/zephyr/zephyr.elf"`
  - `w25q128_littlefs`：`"executable": "${workspaceFolder}/apps/w25q128_littlefs/build/zephyr/zephyr.elf"`
  - `png_oled_lfs`：`"executable": "${workspaceFolder}/apps/png_oled_lfs/build/zephyr/zephyr.elf"`
- **`clangd` 多工程自动索引（无需手动改路径）**：6 个工程目录下已各自放置 `.clangd`（指定 `CompilationDatabase: build` 并过滤 ARM GCC 专有参数），只要对应工程执行过一次带 `-DCMAKE_EXPORT_COMPILE_COMMANDS=ON` 的编译，打开任意工程的源文件均可自动精准跳转；也可随时通过以下命令离线自检：
  ```bash
  clangd --query-driver=/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-* \
    --check=/home/lixiang/zephyrproject/apps/png_oled_lfs/src/png_decoder.c --check-lines=1-1
  ```

---

## 10. 常用排错指令速查

```bash
# 1. 单独验证 ST-Link V2 与 STM32F103ZET6 硬件连接及参考电压（应显示 ~3.2V 与 Cortex-M3）
openocd -f interface/stlink.cfg -f target/stm32f1x.cfg \
  -c "gdb_port disabled; tcl_port disabled; telnet_port disabled; init; targets; exit"

# 2. 检查最终合并后的设备树节点（验证 .overlay 引脚是否生效，替换 <app>）
grep -n -A 25 'oled_spi:' apps/<app>/build/zephyr/zephyr.dts
grep -n -A 10 'buzzer {' apps/dino_game/build/zephyr/zephyr.dts
grep -n -A 35 'spi@40003800' apps/<app>/build/zephyr/zephyr.dts

# 3. 检查某项 Kconfig 是否最终生效（例如检查 STM32 休眠调试保持、LVGL 内存池、SPI NOR / LittleFS）
grep -E 'STM32_ENABLE_DEBUG_SLEEP_STOP|SPI_BITBANG|SSD1306|LV_COLOR_FORMAT_I1|LV_Z_MEM_POOL_SIZE|SPI_NOR|FILE_SYSTEM_LITTLEFS' \
  apps/<app>/build/zephyr/.config
```
