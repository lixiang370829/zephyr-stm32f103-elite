# WSL2 下 STM32F103ZET6（正点原子精英 V1.4）Zephyr RTOS 开发、编译与调试指南

本文档基于 **WSL2 (Ubuntu 24.04.5 LTS)** 与 **正点原子 ALIENTEK 精英 STM32F103ZET6 V1.4 开发板 + ST-Link V2** 实际搭建并端到端跑通的全过程整理而成。所有路径、版本号、命令、配置与避坑记录均来自本次真实验证结果。

---

## 1. 环境清单

### 1.1 硬件参数

| 项目 | 实际配置 |
| :--- | :--- |
| 开发板 | 正点原子 ALIENTEK 精英 STM32F103ZET6 V1.4 |
| 原理图 | `/home/lixiang/zephyrproject/Elite STM32F1_V1.4_SCH.pdf` |
| 主控芯片 | ST 原装 **STM32F103ZET6**（LQFP144，512 KB Flash / 64 KB SRAM，OpenOCD 读出 `device id = 0x10036414`，Cortex-M3 r1p1，6 硬件断点 / 4 观察点） |
| 外部晶振 | HSE `8 MHz` (`Y2`) → PLL ×9 = `72 MHz`；LSE `32.768 kHz` (`Y1`) |
| 调试器 | **ST-Link V2**（VID:PID `0483:3748`，固件 `V2J24S4 (API v2)`，SWD 接口） |
| 板载 USB 转串口 | CH340G（`USB_232` 接口，通过 `P3` 跳帽接 `USART1: PA9/PA10`） |
| Zephyr 基准板型 | `waveshare_open103z`（SoC: `stm32f103xe`，通过 `.overlay` 覆盖板级差异引脚） |

### 1.2 软件与工具版本

| 组件 | 实测版本 / 路径 |
| :--- | :--- |
| 宿主机环境 | Windows + WSL2（发行版：`wsl_ubuntu`） |
| Linux 发行版 | Ubuntu 24.04.5 LTS (`Noble Numbat`)，`systemd` + `systemd-udevd` 已启用 |
| WSL2 内核 | `6.6.36.6-microsoft-standard-WSL2+`（已启用 `CONFIG_USBIP_CORE=y`、`CONFIG_USBIP_VHCI_HCD=y`、`CONFIG_USB_SERIAL_CH341=m`、`CONFIG_USB_ACM=m`） |
| 构建基础工具 | `cmake 3.28.3`、`ninja 1.11.1`、`dtc 1.7.0`、`python3 3.12.3`、`git 2.43.0`、`gperf 3.1`、`ccache 4.9.1`、`dfu-util 0.11` |
| 调试与 USB 工具 | 系统 `openocd 0.12.0` + SDK 内置 `openocd 0.12.0-01050-g91bd278a5`、`lsusb (usbutils) 017` |
| Python 独立虚拟环境 | `/home/lixiang/zephyrproject/.venv`（与系统 Python 严格隔离） |
| West 版本 | `v1.5.0` |
| Zephyr 源码版本 | **`v4.5.0`**（commit `41d10b597`，浅克隆 `--depth=1`） |
| 已拉取精简模块 | `hal_stm32`、`cmsis`、`cmsis_6`、`picolibc`（过滤规则：`manifest.project-filter = "-.*,+hal_stm32,+cmsis,+cmsis_6,+picolibc"`） |
| Zephyr SDK 版本 | **`1.0.1`**（仅安装 `arm-zephyr-eabi` + `hosttools`，路径：`/home/lixiang/zephyrproject/zephyr-sdk-1.0.1`） |
| 交叉编译器 / GDB | `arm-zephyr-eabi-gcc 14.3.0` / `arm-zephyr-eabi-gdb 16.2`（位于 `zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/`） |
| CMake 包注册表 | `~/.cmake/packages/Zephyr` 与 `~/.cmake/packages/Zephyr-sdk` |

### 1.3 工作区目录结构

工作区位于 WSL2 原生 ext4 文件系统（`/dev/sdc`），**严禁放在 `/mnt/c` 等 Windows 挂载目录下**以免构建性能急剧下降及权限异常：

```text
/home/lixiang/zephyrproject/
├── .venv/                         # (~919 MB) 独立 Python 虚拟环境（west、pyelftools、pyserial 等）
├── .vscode/                       # Antigravity IDE / VS Code 调试与 clangd 配置
│   ├── launch.json                # Cortex-Debug + OpenOCD + ST-Link V2 配置
│   └── settings.json              # compile_commands.json 与交叉编译器索引配置
├── .west/                         # West 工作区配置（含 STM32 精简模块过滤规则）
├── apps/                          # 用户独立应用工程目录（不污染 zephyr 主干源码）
│   └── blinky/
│       ├── CMakeLists.txt
│       ├── prj.conf               # Kconfig 裁剪与调试休眠保持配置
│       ├── boards/
│       │   └── waveshare_open103z.overlay   # 正点原子精英 V1.4 引脚覆盖文件
│       ├── src/main.c
│       └── build/                 # 构建产物（zephyr.elf/bin/hex、compile_commands.json、zephyr.dts）
├── modules/                       # (~1.4 GB) 精简拉取的 hal_stm32、cmsis、cmsis_6、picolibc
├── zephyr/                        # (~707 MB) Zephyr v4.5.0 官方主干源码（保持干净无修改）
├── zephyr-sdk-1.0.1/              # (~2.0 GB) 仅含 arm-zephyr-eabi 与 hosttools 的精简 SDK
├── Elite STM32F1_V1.4_SCH.pdf     # 开发板原理图
└── ZEPHYR_STM32F103_WSL_GUIDE.md  # 本文档
```

### 1.4 环境变量加载方式

每次打开新的 WSL2 终端进行开发前，只需激活虚拟环境（因 `Zephyr` 与 `Zephyr-sdk` 已注册至 `~/.cmake/packages/`，`west` 会自动定位源码与 SDK）：

```bash
cd /home/lixiang/zephyrproject
source /home/lixiang/zephyrproject/.venv/bin/activate
```

如果需要在工作区外编译独立工程，或显式固定环境变量，可同时加载 Zephyr 官方环境脚本：

```bash
source /home/lixiang/zephyrproject/.venv/bin/activate
source /home/lixiang/zephyrproject/zephyr/zephyr-env.sh
export ZEPHYR_SDK_INSTALL_DIR=/home/lixiang/zephyrproject/zephyr-sdk-1.0.1
```

也可在 `~/.bashrc` 中添加一个快捷别名（按需启用，避免污染默认 Shell）：

```bash
alias zenv='cd /home/lixiang/zephyrproject && source /home/lixiang/zephyrproject/.venv/bin/activate && export ZEPHYR_SDK_INSTALL_DIR=/home/lixiang/zephyrproject/zephyr-sdk-1.0.1'
```

### 1.5 按需增补 West 模块（可选）

当前工作区仅拉取了 STM32 基础开发所需的 4 个模块。若后续需要文件系统（`littlefs` / `fatfs`）、图形库（`lvgl`）或 SEGGER RTT（`segger`），只需追加到过滤器并更新：

```bash
source /home/lixiang/zephyrproject/.venv/bin/activate
west config manifest.project-filter -- "-.*,+hal_stm32,+cmsis,+cmsis_6,+picolibc,+littlefs"
west update --narrow -o=--depth=1
```

---

## 2. 日常开发高频命令速查

以下命令默认已执行 `source /home/lixiang/zephyrproject/.venv/bin/activate` 且位于 `/home/lixiang/zephyrproject`。

### 2.1 编译与构建

```bash
# 首次全量清理编译（并生成 compile_commands.json 供 IDE/clangd 跳转）
west build -p always -b waveshare_open103z apps/blinky -d apps/blinky/build \
  -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON

# 日常增量编译（修改 src/main.c、prj.conf 或 .overlay 后）
west build -d apps/blinky/build

# 直接用官方示例 + 外部 overlay 临时验证（不新建工程时）
west build -p always -b waveshare_open103z zephyr/samples/basic/hello_world \
  -d build_hello -- -DDTC_OVERLAY_FILE=/home/lixiang/zephyrproject/apps/blinky/boards/waveshare_open103z.overlay
```

### 2.2 清理构建产物

```bash
# 仅清理目标文件（保留 CMake 缓存）
west build -d apps/blinky/build -t clean

# 彻底重置构建目录（等同于下次加 -p always）
rm -rf apps/blinky/build
```

### 2.3 查看 Flash / RAM 内存占用

```bash
# 1. 快速查看 text / data / bss 段大小
/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-size \
  apps/blinky/build/zephyr/zephyr.elf

# 2. 按模块/文件/符号层级展开 ROM (Flash) 占用报告（同时生成 build/rom.json）
west build -d apps/blinky/build -t rom_report

# 3. 按模块/文件/符号层级展开 RAM 占用报告（同时生成 build/ram.json）
west build -d apps/blinky/build -t ram_report
```

> **本次 `apps/blinky` 实测占用参考**：
> - 默认优化（`-Os`，仅 `CONFIG_GPIO=y`）：`FLASH = 15,236 B / 512 KB (2.91%)`，`RAM = 4,208 B / 64 KB (6.42%)`，`zephyr.bin = 15 KB`，`zephyr.elf = 469 KB`。
> - 开启调试配置（`CONFIG_STM32_ENABLE_DEBUG_SLEEP_STOP=y` + `CONFIG_DEBUG_OPTIMIZATIONS=y`）：`FLASH = 20,044 B / 512 KB (3.82%)`，`RAM = 4,208 B / 64 KB (6.42%)`。

### 2.4 图形化配置（menuconfig / guiconfig）

```bash
# 终端交互式 Kconfig 配置界面（推荐）
west build -d apps/blinky/build -t menuconfig

# 图形窗口配置界面（依赖已安装的 python3-tk 与 WSLg）
west build -d apps/blinky/build -t guiconfig
```

> **注意**：`menuconfig` 修改的内容保存在 `build/zephyr/.config` 中，执行 `-p always` 清空构建目录后会丢失；确认生效的配置项应持久化写入工程的 `prj.conf`。

### 2.5 烧录固件

```bash
# 标准烧录（自动调用 OpenOCD + ST-Link V2 擦除、写入 zephyr.hex 并复位运行）
west flash -d apps/blinky/build

# 若芯片当前运行了关闭 SWD 休眠调试的旧固件导致连接失败，可在硬件复位下强行接管烧录：
west flash -d apps/blinky/build -- \
  --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"
```

### 2.6 命令行 GDB 单步调试

```bash
# 一键启动 OpenOCD GDB Server 并进入 arm-zephyr-eabi-gdb 交互调试
west debug -d apps/blinky/build

# 仅附加到正在运行的程序（不重新烧录）
west attach -d apps/blinky/build
```

进入 `(gdb)` 提示符后的常用命令：

```gdb
b main               # 在 main 函数打硬件断点
c                    # 继续运行（continue）直至命中断点
n                    # 单步步过（next）
s                    # 单步步入（step）
bt                   # 查看当前调用栈
p led_state          # 查看变量值
info registers       # 查看 Cortex-M3 寄存器
monitor reset halt   # 复位芯片并停在复位入口
monitor reset run    # 复位并全速运行
q                    # 退出 GDB
```

---

## 3. Windows 端调试器挂载与串口查看流程

### 3.1 日常插拔后挂载 ST-Link V2（Windows 管理员 PowerShell）

ST-Link V2（本次 `BUSID` 为 `1-7`，`VID:PID = 0483:3748`）已完成 `bind` 持久化绑定。**每次重新插拔调试器或重启电脑后**，在 Windows PowerShell 中执行：

```powershell
# 1. 查看当前 BUSID（注意换 USB 口时 BUSID 可能变化）
usbipd list

# 2. 若 STATE 为 "Not shared"，首次需以管理员权限执行绑定
usbipd bind --busid 1-7

# 3. 挂载到 WSL2（STATE 变为 "Attached"）
usbipd attach --wsl --busid 1-7

# （可选）使用完毕归还给 Windows（如用 STM32CubeProgrammer / Keil）
usbipd detach --busid 1-7
```

### 3.2 WSL2 内验证识别与免 `sudo` 权限

挂载后在 WSL2 终端中验证：

```bash
lsusb
# 预期输出包含：
# Bus 001 Device 002: ID 0483:3748 STMicroelectronics ST-LINK/V2

# 检查设备节点权限（应为 plugdev 组可读写）
ls -la /dev/bus/usb/001/
```

当前系统通过 apt 安装 `openocd` 已自带 `/usr/lib/udev/rules.d/60-openocd.rules`，且 `lixiang` 已在 `plugdev` 组，故全程免 `sudo`。如果后续迁移到新 WSL2 实例，或需要同时免 `sudo` 访问 CH340 串口，可执行以下一次性规则配置：

```bash
sudo tee /etc/udev/rules.d/99-stm32-zephyr.rules >/dev/null <<'EOF'
# ST-Link V2 / V2.1 / V3
SUBSYSTEM=="usb", ATTR{idVendor}=="0483", ATTR{idProduct}=="3748", MODE="0660", GROUP="plugdev"
SUBSYSTEM=="usb", ATTR{idVendor}=="0483", ATTR{idProduct}=="374b", MODE="0660", GROUP="plugdev"
SUBSYSTEM=="usb", ATTR{idVendor}=="0483", ATTR{idProduct}=="374e", MODE="0660", GROUP="plugdev"
# CH340G USB-to-UART (正点原子板载 USB_232)
SUBSYSTEM=="tty", ATTRS{idVendor}=="1a86", ATTRS{idProduct}=="7523", MODE="0660", GROUP="dialout"
EOF
sudo usermod -aG plugdev,dialout $USER
sudo udevadm control --reload-rules && sudo udevadm trigger
```

> 修改用户组后需重新打开 WSL2 终端（或执行 `wsl --shutdown` 重启 WSL）使新组生效。

### 3.3 串口日志查看流程（USART1: `PA9`/`PA10`，`115200 8N1`）

确认开发板 **`P3` 跳帽已短接**（将 `PA9`/`PA10` 连接至板载 CH340G），并用 USB 线连接 `USB_232` 口，有两种推荐查看方式：

- **方式 A（推荐，最稳定省心）：直接在 Windows 端查看**
  - 不必将 CH340G 透传给 WSL2，直接在 Windows 设备管理器查看 `USB-SERIAL CH340 (COMx)`，使用 SSCOM / XCOM / MobaXterm / Tera Term 打开对应 `COMx`（波特率 `115200`、数据位 `8`、停止位 `1`、无校验、无流控）。
  - 运行 `apps/blinky` 时每秒输出：
    ```text
    *** Booting Zephyr OS build v4.5.0 ***
    LED state: OFF
    LED state: ON
    ```

- **方式 B：将 CH340G 透传到 WSL2 内查看**
  1. 在 Windows PowerShell 中找到 CH340（`1a86:7523`）对应的 `<BUSID>`，执行 `usbipd bind --busid <BUSID>` 与 `usbipd attach --wsl --busid <BUSID>`；
  2. 当前 WSL2 内核已编译 `CONFIG_USB_SERIAL_CH341=m`，WSL2 中会自动出现 `/dev/ttyUSB0`（确认 `ls -la /dev/ttyUSB0`）；
  3. 直接使用 `.venv` 中已随 Zephyr 安装好的 `pyserial` 工具打开串口（按 `Ctrl+]` 退出）：
     ```bash
     source /home/lixiang/zephyrproject/.venv/bin/activate
     python3 -m serial.tools.miniterm /dev/ttyUSB0 115200
     ```

---

## 4. 自定义引脚修改说明（`.overlay` 与 `prj.conf`）

Zephyr 推荐**保持 `zephyr/` 主干源码零改动**，通过工程内 `boards/<board>.overlay` 与 `prj.conf` 适配实际硬件。

### 4.1 正点原子精英 V1.4 原理图与 `waveshare_open103z` 引脚对照表

| 外设 | 正点原子精英 V1.4 引脚 | `waveshare_open103z` 默认 | 适配说明 |
| :--- | :--- | :--- | :--- |
| **LED0 (`DS0` 红灯)** | **`PB5`**（低电平有效） | `PF6`（高电平有效） | 已在 `.overlay` 覆盖为 `led0` |
| **LED1 (`DS1` 绿灯)** | **`PE5`**（低电平有效） | `PF7`（高电平有效） | 已在 `.overlay` 覆盖为 `led1` |
| **KEY0** | **`PE4`**（接地，上拉/低有效） | `PG6` | 已在 `.overlay` 覆盖为 `sw0` |
| **KEY1** | **`PE3`**（接地，上拉/低有效） | 无 | 已在 `.overlay` 新增为 `sw1` |
| **WK_UP** | **`PA0`**（接 3.3V，下拉/高有效） | 无 | 已在 `.overlay` 新增为 `wk_up` |
| **USART1 (USB_232)** | `PA9` (TX) / `PA10` (RX) | `PA9` / `PA10` @ 115200 | 完全一致，无需覆盖 |
| **I2C1 (24C02 EEPROM)** | `PB6` (SCL) / `PB7` (SDA) | `PB6` / `PB7` | 完全一致 |
| **SPI2 (W25Q128 Flash)** | `PB12` (CS), `PB13` (SCK), `PB14` (MISO), `PB15` (MOSI) | `PB12`..`PB15` | 完全一致 |
| **BEEP (蜂鸣器)** | `PB8`（S8050 高电平有效） | 未定义 | 可在 `.overlay` 自定义节点启用 |
| **USB Device** | `PA11` (D-) / `PA12` (D+, 固定 1.5kΩ 上拉) | 额外声明了 `disconnect-gpios = <&gpiog 15>` | 已在 `.overlay` 删除 `disconnect-gpios` |

### 4.2 使用 `.overlay` 覆盖引脚的方法

在应用工程目录内创建 `boards/waveshare_open103z.overlay`，编译 `-b waveshare_open103z` 时 CMake 会**自动识别并合并**该文件（无需手动加 `-DDTC_OVERLAY_FILE`）。本次工程使用的 `/home/lixiang/zephyrproject/apps/blinky/boards/waveshare_open103z.overlay` 如下：

```dts
/ {
	model = "ALIENTEK Elite STM32F103ZET6 V1.4";

	leds {
		/delete-node/ led_3;
		/delete-node/ led_4;

		led_1: led_1 {
			gpios = <&gpiob 5 GPIO_ACTIVE_LOW>;
			label = "DS0 Red LED (PB5)";
		};

		led_2: led_2 {
			gpios = <&gpioe 5 GPIO_ACTIVE_LOW>;
			label = "DS1 Green LED (PE5)";
		};
	};

	gpio_keys {
		/delete-node/ joystick_enter;
		/delete-node/ joystick_right;
		/delete-node/ joystick_up;
		/delete-node/ joystick_down;
		/delete-node/ joystick_left;

		button: button {
			label = "KEY0 (PE4)";
			gpios = <&gpioe 4 (GPIO_PULL_UP | GPIO_ACTIVE_LOW)>;
			zephyr,code = <INPUT_KEY_0>;
		};

		key1: key1 {
			label = "KEY1 (PE3)";
			gpios = <&gpioe 3 (GPIO_PULL_UP | GPIO_ACTIVE_LOW)>;
			zephyr,code = <INPUT_KEY_1>;
		};

		wk_up: wk_up {
			label = "WK_UP (PA0)";
			gpios = <&gpioa 0 (GPIO_PULL_DOWN | GPIO_ACTIVE_HIGH)>;
			zephyr,code = <INPUT_KEY_WAKEUP>;
		};
	};

	aliases {
		/delete-property/ led2;
		/delete-property/ led3;
		led0 = &led_1;
		led1 = &led_2;
		sw0 = &button;
		sw1 = &key1;
	};
};

&usb {
	/delete-property/ disconnect-gpios;
};
```

若需要追加外设（例如启用 `PB8` 蜂鸣器或在 `&i2c1` 下挂载 `24c02` EEPROM），只需在同一个 `.overlay` 文件中追加节点并在 `prj.conf` 中开启对应驱动 Kconfig（如 `CONFIG_I2C=y`、`CONFIG_EEPROM=y`、`CONFIG_SPI=y`）。

### 4.3 `prj.conf` 推荐基础配置

开发与调试阶段，建议在每个工程的 `prj.conf` 中保留以下调试友好项（量产低功耗发布时再关闭）：

```ini
CONFIG_GPIO=y
# 保持 STM32F1 在 WFI 休眠期间 SWD 调试时钟不断开（强烈推荐！）
CONFIG_STM32_ENABLE_DEBUG_SLEEP_STOP=y
# 开启 -Og 调试友好优化，避免单步跳转错乱和局部变量被优化掉
CONFIG_DEBUG_OPTIMIZATIONS=y
# （可选）若需要在 GDB / IDE 中查看 Zephyr 多线程列表，取消下行注释：
# CONFIG_DEBUG_THREAD_INFO=y
```

### 4.4 验证设备树合并结果

每次修改 `.overlay` 后，可直接检查编译生成的最终合并设备树文件，确认节点和引脚值准确生效：

```bash
grep -n -A 15 'leds {' apps/blinky/build/zephyr/zephyr.dts
```

---

## 5. Antigravity IDE / VS Code 调试与代码索引配置说明

以 `/home/lixiang/zephyrproject` 作为 WSL 远程工作区根目录打开 Antigravity IDE（或 VS Code），本次已自动生成两个核心配置文件：

### 5.1 图形化单步调试（`.vscode/launch.json`）

前置插件：在 WSL 侧安装 **Cortex-Debug**（`marus25.cortex-debug`）。

文件位置：`/home/lixiang/zephyrproject/.vscode/launch.json`（已内置 **Launch 下载调试** 与 **Attach 附加调试** 两种配置）：

```json
{
    "version": "0.2.0",
    "configurations": [
        {
            "name": "Zephyr Debug (OpenOCD + ST-Link V2)",
            "cwd": "${workspaceFolder}",
            "executable": "${workspaceFolder}/apps/blinky/build/zephyr/zephyr.elf",
            "request": "launch",
            "type": "cortex-debug",
            "runToEntryPoint": "main",
            "servertype": "openocd",
            "serverpath": "/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/hosttools/sysroots/x86_64-pokysdk-linux/usr/bin/openocd",
            "gdbPath": "/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb",
            "searchDir": [
                "/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/hosttools/sysroots/x86_64-pokysdk-linux/usr/share/openocd/scripts"
            ],
            "configFiles": [
                "${workspaceFolder}/zephyr/boards/waveshare/open103z/support/openocd.cfg"
            ],
            "openOCDLaunchCommands": [
                "reset_config srst_only srst_nogate connect_assert_srst"
            ],
            "device": "STM32F103ZE",
            "interface": "swd",
            "showDevDebugOutput": "raw"
        }
    ]
}
```

**配置要点**：
1. **`gdbPath` 路径**：Zephyr SDK 1.0.1 工具链位于 `gnu/arm-zephyr-eabi/bin/` 子目录下。
2. **`openOCDLaunchCommands`**：加入 `reset_config srst_only srst_nogate connect_assert_srst`，即使误刷了未开启 `DBG_SLEEP` 的固件也能一键按 `F5` 复位接管。
3. **切换新工程时**：仅需修改 `executable` 指向对应工程的 `build/zephyr/zephyr.elf`。
4. **开启 RTOS 线程视图（可选）**：在 `prj.conf` 加入 `CONFIG_DEBUG_THREAD_INFO=y` 后，可在 `launch.json` 对应配置中增加 `"rtos": "Zephyr"`。

### 5.2 代码跳转与补全（`compile_commands.json` + `.vscode/settings.json`）

前置插件：推荐安装 **clangd**（`llvm-vs-code-extensions.vscode-clangd`，建议禁用或卸载 Microsoft C/C++ IntelliSense 以免冲突）。

1. 编译时加上 `-- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON` 生成 `apps/blinky/build/compile_commands.json`；
2. 已配置 `/home/lixiang/zephyrproject/.vscode/settings.json`：
   ```json
   {
       "clangd.arguments": [
           "--compile-commands-dir=${workspaceFolder}/apps/blinky/build",
           "--query-driver=/home/lixiang/zephyrproject/zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-*"
       ],
       "C_Cpp.default.compileCommands": "${workspaceFolder}/apps/blinky/build/compile_commands.json"
   }
   ```
   其中 `--query-driver` 允许 `clangd` 自动查询 ARM 交叉编译器的系统头文件路径，从而准确解析 `<zephyr/kernel.h>`、DeviceTree 生成宏 `DT_ALIAS(led0)` 与 STM32 HAL 头文件，避免头文件标红。

---

## 6. 本次实操避坑记录

以下均为本次从零搭建与真机联调过程中**实际遇到的报错**、定位过程与最终根治方案：

### 坑 1：未安装 Zephyr Python 依赖前调用 `west zephyr-export` / `west sdk` 报错
- **报错信息**：
  - `ModuleNotFoundError: No module named 'jsonschema'`（执行 `west zephyr-export` 时）
  - `ModuleNotFoundError: No module named 'patoolib'`（执行 `west sdk` 时）
- **根因**：`west` 扩展命令脚本位于 `zephyr/scripts/west_commands/`，依赖 Zephyr 自身的 Python 依赖包。
- **解决**：在 `west init` 与 `west update` 后，**先执行** `west packages pip --install`（在激活 `.venv` 的前提下），再执行 `west zephyr-export` 与 SDK 安装。

### 坑 2：`west sdk install` 触发 GitHub REST API 匿名限流（HTTP 403）
- **报错信息**：
  `Exception: Failed to fetch: 403, {"message":"API rate limit exceeded for ..."}`
- **根因**：`west sdk install` 通过匿名请求访问 `api.github.com/repos/zephyrproject-rtos/sdk-ng/releases`（每 IP 每小时限 60 次），共享出口 IP 极易触发限流。
- **解决**：不依赖 API，直接从 GitHub Releases 下载与 `zephyr/SDK_VERSION`（`1.0.1`）一致的精简基础包并用官方 `setup.sh` 仅拉取 ARM 工具链：
  ```bash
  wget https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v1.0.1/zephyr-sdk-1.0.1_linux-x86_64_minimal.tar.xz
  wget https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v1.0.1/sha256.sum
  sha256sum --ignore-missing -c sha256.sum
  tar xf zephyr-sdk-1.0.1_linux-x86_64_minimal.tar.xz
  ./zephyr-sdk-1.0.1/setup.sh -t arm-zephyr-eabi -h -c
  ```

### 坑 3：Zephyr SDK 1.0.1 目录布局变更（与 0.16/0.17 旧文档不同）
- **现象**：旧教程中工具链路径写为 `zephyr-sdk-<ver>/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb`，在 SDK 1.0.1 中该路径不存在。
- **根因**：Zephyr SDK 1.0.0 起重构了目录布局，GNU 工具链统一移至 `gnu/` 下，OpenOCD 等宿主机工具移至 `hosttools/` 下。
- **解决**：在 `launch.json`、`settings.json` 及脚本中使用新路径：
  - GDB：`zephyr-sdk-1.0.1/gnu/arm-zephyr-eabi/bin/arm-zephyr-eabi-gdb`
  - OpenOCD：`zephyr-sdk-1.0.1/hosttools/sysroots/x86_64-pokysdk-linux/usr/bin/openocd`

### 坑 4：OpenOCD 连接报 `Target voltage: 0.000000` 与 `init mode failed`
- **报错信息**：
  ```text
  Info : STLINK V2J24S4 (API v2) VID:PID 0483:3748
  Info : Target voltage: 0.000000
  Error: target voltage may be too low for reliable debugging
  Error: init mode failed (unable to connect to the target)
  ```
- **根因**：标准 ST-Link V2（20-pin）默认不给开发板供电，仅通过 Pin 1/2 采样目标板 `3.3V` 参考电压；开发板未连接或未按下电源开关 `K1` 上电时，电压读数为 `0 V`。
- **解决**：接好 ST-Link 与开发板 20-pin JTAG/SWD 接口，给开发板供电并按下 `K1` 开关（确认 `PWR` 灯亮），重新探测电压恢复为 `3.19~3.21 V`，连接正常。

### 坑 5（核心）：首次烧录默认 `blinky` 后 SWD 通信断开，无法再次调试
- **报错信息**：
  ```text
  Error: jtag status contains invalid mode value - communication failure
  Polling target stm32f1x.cpu failed, trying to reexamine
  ```
- **根因**：检查 `zephyr/soc/st/stm32/common/soc_config.c` 发现，当 `CONFIG_STM32_ENABLE_DEBUG_SLEEP_STOP` 未启用时（默认 `n`），Zephyr 在启动阶段 `PRE_KERNEL_1` 会主动调用 `LL_DBGMCU_DisableDBGSleepMode()` 关闭休眠期调试模块。而 `blinky` 在主循环中调用 `k_msleep(1000)` 使 CPU 进入 idle 线程并执行 `WFI` 指令进入 Sleep 模式，导致 STM32F103 关闭 SWD 时钟，ST-Link 立即掉线。
- **解决**：
  1. **恢复芯片连接**：利用 20-pin 线已连接的 `NRST` 引脚，在硬件复位下烧录：
     ```bash
     west flash -d apps/blinky/build -- \
       --cmd-pre-init "reset_config srst_only srst_nogate connect_assert_srst"
     ```
  2. **彻底根治**：在工程 `prj.conf` 中加入 `CONFIG_STM32_ENABLE_DEBUG_SLEEP_STOP=y`（并在 `.vscode/launch.json` 中保留 `connect_assert_srst` 兜底）。重新编译烧录后，无附加参数的 `west flash` 与 `west debug` 均稳定通过。

### 附注：编译日志中的 `ccache` 版本提示
- 构建输出中可见 `-- Could NOT find Ccache: Found unsuitable version "4.9.1", but required is at least "4.12"`，随后紧跟 `-- Using ccache: /usr/bin/ccache`。这是 Ubuntu 24.04 软件源自带 `ccache 4.9.1` 与 Zephyr v4.5.0 CMake 脚本版本检查的温和提示，**不影响正常编译与缓存加速**，无需手动替换系统 `ccache`。
