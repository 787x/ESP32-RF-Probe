"""ESP32-C5 RF Probe 一键 USB 固件安装与初始化向导（桌面 GUI）.

支持：
- 直接运行：python tools/flasher.py
- 双击启动：tools/start_flasher.bat
- 独立打包：dist/RF-Probe-Flasher.exe（内置 --esptool-worker 调度）
"""
from __future__ import annotations

import sys
from pathlib import Path

# Ensure sibling modules under tools/ are importable both in source and frozen mode.
_HERE = Path(__file__).resolve().parent
if str(_HERE) not in sys.path:
    sys.path.insert(0, str(_HERE))

# CRITICAL: Handle frozen esptool worker before importing tkinter so subprocess
# calls inside the PyInstaller --onefile executable return stdout cleanly.
if __name__ == "__main__" and len(sys.argv) >= 2 and sys.argv[1] == "--esptool-worker":
    from flasher_core import run_esptool_worker

    raise SystemExit(run_esptool_worker(sys.argv[2:]))

import ctypes
import threading
import time
import tkinter as tk
from tkinter import filedialog, messagebox, scrolledtext, ttk
import webbrowser

from flasher_core import (
    FirmwareInfo,
    PortInfo,
    ProvisionResult,
    SetupProfile,
    flash_firmware,
    inspect_firmware,
    list_usb_ports,
    load_template,
    probe_chip,
    provision_device,
    read_device_into_profile,
    redact_message,
    resolve_offline_ui,
    save_template,
    validate_profile,
    SECRET_CONFIG_KEYS,
)

# Display-label <-> internal-value mappings for dropdowns.
REGION_CHOICES = ["保持默认", "CN", "US", "JP", "GB", "DE", "FR", "SG", "AU", "KR", "TW", "HK", "00"]
TZ_CHOICES = [
    ("保持默认", "keep"),
    ("CST-8 (中国/UTC+8)", "CST-8"),
    ("UTC0 (协调世界时)", "UTC0"),
    ("JST-9 (日本/UTC+9)", "JST-9"),
    ("KST-9 (韩国/UTC+9)", "KST-9"),
    ("MST7 (UTC-7)", "MST7"),
    ("EST5EDT,M3.2.0/2,M11.1.0/2 (美东)", "EST5EDT,M3.2.0/2,M11.1.0/2"),
    ("PST8PDT,M3.2.0/2,M11.1.0/2 (美西)", "PST8PDT,M3.2.0/2,M11.1.0/2"),
]
SYSTEM_MODE_CHOICES = [
    ("保持默认", "keep"),
    ("0 · NETWORK_STANDBY（待命开热点，出厂默认）", "0"),
    ("1 · MONITOR_AUTO（开机自动采集）", "1"),
    ("2 · MANUAL（手动模式）", "2"),
    ("3 · SCHEDULED（定时计划）", "3"),
    ("4 · BEACON_AUTO（Beacon 自动实验）", "4"),
]
LOG_LEVEL_CHOICES = [
    ("保持默认", "keep"),
    ("0 · NONE（静默）", "0"),
    ("1 · ERROR", "1"),
    ("2 · WARN", "2"),
    ("3 · INFO（默认）", "3"),
    ("4 · DEBUG", "4"),
]
WORK_MODE_CHOICES = [
    ("保持默认 / 仅用下方单项设置", "keep"),
    ("热点交互模式（待命 + SoftAP 热点）", "interactive"),
    ("插电静默采集 · USB 取数（关闭 Wi-Fi 联网和 BLE 管理广播，自动落盘）", "silent_usb"),
    ("插电静默采集 · 定时开窗网页取数（自动落盘）", "silent_window"),
]
RF_PRESET_CHOICES = [
    ("不更改", "keep"),
    ("0 · 均衡监测（BALANCED）", "0"),
    ("1 · 5 GHz 优先（WIFI_5GHZ）", "1"),
    ("2 · Wi-Fi 深度（WIFI_DEEP）", "2"),
    ("3 · BLE 优先（BLE_FOCUS）", "3"),
    ("4 · 802.15.4 优先（IEEE_FOCUS）", "4"),
    ("5 · 低数据量（LOW_DATA）", "5"),
]
TRISTATE_CHOICES = [("不更改", "keep"), ("开启", "on"), ("关闭", "off")]
NET_MODE_CHOICES = [
    ("保持默认", "keep"),
    ("0 · 关闭 Wi-Fi", "0"),
    ("1 · STA（连接外部路由器）", "1"),
    ("2 · SoftAP（设备自建热点，默认）", "2"),
    ("3 · APSTA（同时开热点和连路由器）", "3"),
]
BOOTSTRAP_CHOICES = [
    ("保持默认", "keep"),
    ("1 · 仅热点免密（默认，推荐）", "1"),
    ("0 · 关闭免密（均需 32 位密钥）", "0"),
    ("2 · 局域网全局免密（仅个人可信网）", "2"),
]
PRIVACY_ADDR_CHOICES = [
    ("保持默认", "keep"),
    ("0 · 原始地址", "0"),
    ("1 · 哈希匿名", "1"),
    ("2 · 掩码/截断", "2"),
]
STORAGE_PRESET_CHOICES = [
    ("不更改", "keep"),
    ("6 · 长期记录（LONG_TERM，启用 HR4）", "6"),
    ("7 · 均衡存储（STORAGE_BALANCED，启用 HR4）", "7"),
    ("8 · 详细记录（DETAILED）", "8"),
    ("9 · 仅 RAM（断电丢失）", "9"),
    ("10 · 关闭存储", "10"),
    ("11 · 仅统计（STATS_ONLY，启用 HR4）", "11"),
]
STORAGE_MODE_CHOICES = [
    ("保持默认", "keep"),
    ("0 · 混合模式（RAM 缓存 + Flash 落盘）", "0"),
    ("1 · 仅 RAM（断电丢失）", "1"),
    ("2 · 仅 Flash", "2"),
]
COMPRESSION_CHOICES = [
    ("保持默认", "keep"),
    ("0 · OFF（无压缩）", "0"),
    ("1 · LEGACY（兼容旧版）", "1"),
    ("2 · FAST（快速 LZ4）", "2"),
    ("3 · BALANCED（均衡，默认）", "3"),
    ("4 · MAX（最高压缩率）", "4"),
]
BLOCK_BYTES_CHOICES = [
    ("保持默认", "keep"),
    ("0（沿用 HR3 单条记录）", "0"),
    ("4096（HR4 4 KiB 块）", "4096"),
    ("8192（HR4 8 KiB 块）", "8192"),
    ("16384（HR4 16 KiB 块）", "16384"),
]


def _label_for(choices: list[tuple[str, str]], value: str) -> str:
    for lbl, val in choices:
        if val == value:
            return lbl
    return choices[0][0]


def _value_for(choices: list[tuple[str, str]], label: str) -> str:
    for lbl, val in choices:
        if lbl == label:
            return val
    return label


class FlasherApp:
    def __init__(self, root: tk.Tk) -> None:
        self.root = root
        self.root.title("ESP32-C5 RF Probe — 一键 USB 安装与设置向导")
        self.root.geometry("940x820")
        self.root.minsize(840, 720)

        self.ports: list[PortInfo] = []
        self.firmware: FirmwareInfo | None = None
        self.cancel_event = threading.Event()
        self.worker_thread: threading.Thread | None = None
        self.last_key: str = ""
        self.busy = False

        self._configure_style()
        self._build_vars()
        self._build_ui()
        # A deliberate edit wins even if the user selects the original value again.
        for var, key in (
            (self.sys_mode_var, "system.mode"),
            (self.wifi_en_var, "wifi_monitor.enabled"),
            (self.wifi_b24_var, "wifi_monitor.band24"),
            (self.wifi_b5_var, "wifi_monitor.band5"),
            (self.wifi_dfs_var, "wifi_monitor.dfs"),
            (self.wifi_csi_var, "wifi_monitor.csi"),
            (self.ble_en_var, "ble_monitor.enabled"),
            (self.ieee_en_var, "ieee802154.enabled"),
            (self.ieee_rx_var, "ieee802154.receive_enabled"),
            (self.ieee_ed_var, "ieee802154.energy"),
            (self.storage_en_var, "storage.enabled"),
            (self.storage_mode_var, "storage.mode"),
            (self.compression_var, "storage.compression"),
            (self.block_bytes_var, "storage.block_bytes"),
        ):
            var.trace_add("write", lambda *_, k=key: self.preset_baseline.pop(k, None))
        self.net_mode_var.trace_add("write", lambda *_: self.network_snapshot.pop("net.mode", None))
        self.port_var.trace_add("write", self._clear_result)
        self.refresh_ports()

    def _configure_style(self) -> None:
        style = ttk.Style(self.root)
        for theme in ("vista", "xpnative", "clam"):
            if theme in style.theme_names():
                style.theme_use(theme)
                break
        style.configure("Title.TLabel", font=("Microsoft YaHei UI", 13, "bold"))
        style.configure("Sub.TLabel", foreground="#475569")
        style.configure("Primary.TButton", font=("Microsoft YaHei UI", 10, "bold"), padding=(14, 7))
        style.configure("Card.TLabelframe.Label", font=("Microsoft YaHei UI", 10, "bold"))

    def _build_vars(self) -> None:
        # Device / firmware
        self.port_var = tk.StringVar()
        self.chip_status_var = tk.StringVar(value="未检测")
        self.fw_path_var = tk.StringVar()
        self.fw_info_var = tk.StringVar(value="请选择单文件合并 .bin、正式发布包 .zip 或 rf_probe.bin")
        self.install_mode_var = tk.StringVar(value="full")
        self.erase_nvs_var = tk.BooleanVar(value=False)

        # Master setup switch
        self.setup_enabled_var = tk.BooleanVar(value=True)

        # Tab 1: 基础与启动
        self.sync_time_var = tk.BooleanVar(value=True)
        self.device_name_var = tk.StringVar(value="")
        self.region_var = tk.StringVar(value="保持默认")
        self.tz_var = tk.StringVar(value=TZ_CHOICES[0][0])
        self.sys_mode_var = tk.StringVar(value=SYSTEM_MODE_CHOICES[0][0])
        self.log_level_var = tk.StringVar(value=LOG_LEVEL_CHOICES[0][0])

        # Tab 2: 工作模式与无线采集
        self.work_mode_var = tk.StringVar(value=WORK_MODE_CHOICES[0][0])
        self.offline_s_var = tk.StringVar(value="300")
        self.window_s_var = tk.StringVar(value="60")
        self.rf_preset_var = tk.StringVar(value=RF_PRESET_CHOICES[0][0])
        self.wifi_en_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.wifi_b24_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.wifi_b5_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.wifi_dfs_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.wifi_csi_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.ble_en_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.ieee_en_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.ieee_rx_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.ieee_ed_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])

        # Tab 3: 网络、Wi-Fi 与安全
        self.preset_baseline = {}
        self.network_snapshot = {}
        self.net_mode_var = tk.StringVar(value=NET_MODE_CHOICES[0][0])
        self.ap_ssid_var = tk.StringVar(value="")
        self.ap_pwd_var = tk.StringVar(value="")
        self.ap_ch_var = tk.StringVar(value="保持默认")
        self.sta_ssid_var = tk.StringVar(value="")
        self.sta_pwd_var = tk.StringVar(value="")
        self.backup_ssid_var = tk.StringVar(value="")
        self.backup_pwd_var = tk.StringVar(value="")
        self.bootstrap_var = tk.StringVar(value=BOOTSTRAP_CHOICES[0][0])
        self.priv_addr_var = tk.StringVar(value=PRIVACY_ADDR_CHOICES[0][0])
        self.priv_ssid_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.priv_name_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])

        # Tab 4: 离线存储与压缩
        self.storage_preset_var = tk.StringVar(value=STORAGE_PRESET_CHOICES[0][0])
        self.storage_en_var = tk.StringVar(value=TRISTATE_CHOICES[0][0])
        self.storage_mode_var = tk.StringVar(value=STORAGE_MODE_CHOICES[0][0])
        self.compression_var = tk.StringVar(value=COMPRESSION_CHOICES[0][0])
        self.block_bytes_var = tk.StringVar(value=BLOCK_BYTES_CHOICES[0][0])
        self.format_history_var = tk.BooleanVar(value=False)

        # Tab 5: 高级与批量部署
        self.bundle_path_var = tk.StringVar(value="")
        self.tls_cert_var = tk.StringVar(value="")
        self.tls_key_var = tk.StringVar(value="")

        # Progress & result
        self.stage_var = tk.StringVar(value="就绪")
        self.progress_var = tk.DoubleVar(value=0.0)
        self.result_var = tk.StringVar(value="安装完成后将在此显示设备连接信息与管理密钥操作。")

    def _build_ui(self) -> None:
        outer = ttk.Frame(self.root, padding=12)
        outer.pack(fill=tk.BOTH, expand=True)

        # Header
        hdr = ttk.Frame(outer)
        hdr.pack(fill=tk.X, pady=(0, 8))
        left = ttk.Frame(hdr)
        left.pack(side=tk.LEFT, fill=tk.X, expand=True)
        ttk.Label(left, text="ESP32-C5 RF Probe 一键安装与设置向导", style="Title.TLabel").pack(anchor="w")
        ttk.Label(
            left,
            text="连接 USB → 选择固件 → 按需自定义初始化配置 → 一键完成烧录、校时与启动设置",
            style="Sub.TLabel",
        ).pack(anchor="w", pady=(2, 0))

        tpl_bar = ttk.Frame(hdr)
        tpl_bar.pack(side=tk.RIGHT)
        ttk.Button(tpl_bar, text="加载模板", command=self.on_load_template).pack(side=tk.LEFT, padx=2)
        ttk.Button(tpl_bar, text="保存模板", command=self.on_save_template).pack(side=tk.LEFT, padx=2)
        ttk.Button(tpl_bar, text="恢复默认", command=self.on_reset_wizard).pack(side=tk.LEFT, padx=2)

        # Step 1: Device connection
        dev_frame = ttk.LabelFrame(outer, text=" 1. 连接 USB 设备 ", style="Card.TLabelframe", padding=8)
        dev_frame.pack(fill=tk.X, pady=(0, 8))
        self.port_combo = ttk.Combobox(dev_frame, textvariable=self.port_var, state="readonly", width=44)
        self.port_combo.pack(side=tk.LEFT, padx=(0, 6))
        ttk.Button(dev_frame, text="刷新端口", command=self.refresh_ports).pack(side=tk.LEFT, padx=2)
        ttk.Button(dev_frame, text="检测芯片", command=self.on_probe_chip).pack(side=tk.LEFT, padx=2)
        ttk.Button(dev_frame, text="从设备读取设置", command=self.on_read_device).pack(side=tk.LEFT, padx=2)
        ttk.Label(dev_frame, textvariable=self.chip_status_var, style="Sub.TLabel").pack(side=tk.RIGHT, padx=4)

        # Step 2: Firmware selection
        fw_frame = ttk.LabelFrame(outer, text=" 2. 选择固件与安装方式 ", style="Card.TLabelframe", padding=8)
        fw_frame.pack(fill=tk.X, pady=(0, 8))
        row1 = ttk.Frame(fw_frame)
        row1.pack(fill=tk.X)
        ttk.Entry(row1, textvariable=self.fw_path_var, state="readonly").pack(side=tk.LEFT, fill=tk.X, expand=True, padx=(0, 6))
        ttk.Button(row1, text="选择固件 (.bin / .zip)...", command=self.on_browse_fw).pack(side=tk.LEFT)
        ttk.Label(fw_frame, textvariable=self.fw_info_var, style="Sub.TLabel", wraplength=860, justify="left").pack(
            anchor="w", pady=(6, 4)
        )
        row2 = ttk.Frame(fw_frame)
        row2.pack(fill=tk.X)
        self.rb_full = ttk.Radiobutton(
            row2, text="全新安装（引导 + 分区表 + 应用）", variable=self.install_mode_var, value="full"
        )
        self.rb_full.pack(side=tk.LEFT, padx=(0, 14))
        self.rb_app_flash = ttk.Radiobutton(
            row2, text="仅更新应用（Flash 0x20000）", variable=self.install_mode_var, value="app_flash"
        )
        self.rb_app_flash.pack(side=tk.LEFT, padx=(0, 14))
        self.rb_app_ota = ttk.Radiobutton(
            row2, text="仅更新应用（USB OTA 无损升级）", variable=self.install_mode_var, value="app_ota"
        )
        self.rb_app_ota.pack(side=tk.LEFT, padx=(0, 14))
        self.cb_erase_nvs = ttk.Checkbutton(row2, text="清除旧 NVS 配置 (0x9000)", variable=self.erase_nvs_var)
        self.cb_erase_nvs.pack(side=tk.RIGHT)

        # Step 3: 5-Tab Setup Wizard
        cfg_frame = ttk.LabelFrame(outer, text=" 3. 烧录后必要与自定义设置 ", style="Card.TLabelframe", padding=8)
        cfg_frame.pack(fill=tk.BOTH, expand=False, pady=(0, 8))

        ttk.Checkbutton(
            cfg_frame,
            text="烧录完成后自动应用以下初始化设置（取消勾选则仅烧录固件）",
            variable=self.setup_enabled_var,
        ).pack(anchor="w", pady=(0, 6))

        nb = ttk.Notebook(cfg_frame)
        nb.pack(fill=tk.BOTH, expand=True)

        self._build_tab_basic(nb)
        self._build_tab_rf(nb)
        self._build_tab_net(nb)
        self._build_tab_storage(nb)
        self._build_tab_advanced(nb)

        # Step 4: Actions, Progress & Logs
        act_frame = ttk.Frame(outer)
        act_frame.pack(fill=tk.X, pady=(0, 6))
        self.btn_start = ttk.Button(
            act_frame, text="开始一键安装与设置", style="Primary.TButton", command=self.on_start_all
        )
        self.btn_start.pack(side=tk.LEFT, padx=(0, 8))
        self.btn_apply_only = ttk.Button(
            act_frame, text="仅应用设置（不重刷固件）", command=self.on_apply_only
        )
        self.btn_apply_only.pack(side=tk.LEFT, padx=(0, 8))
        ttk.Label(act_frame, textvariable=self.stage_var, style="Sub.TLabel").pack(side=tk.RIGHT, padx=4)

        pbar = ttk.Progressbar(outer, variable=self.progress_var, maximum=100.0)
        pbar.pack(fill=tk.X, pady=(0, 6))

        log_frame = ttk.LabelFrame(outer, text=" 执行日志（自动隐藏密码与管理密钥） ", padding=4)
        log_frame.pack(fill=tk.BOTH, expand=True, pady=(0, 6))
        self.log_text = scrolledtext.ScrolledText(log_frame, height=9, state="disabled", font=("Consolas", 9))
        self.log_text.pack(fill=tk.BOTH, expand=True)

        # Result Bar
        res_frame = ttk.LabelFrame(outer, text=" 完成与连接 ", padding=6)
        res_frame.pack(fill=tk.X)
        ttk.Label(res_frame, textvariable=self.result_var, justify="left").pack(side=tk.LEFT, fill=tk.X, expand=True)
        self.btn_copy_key = ttk.Button(res_frame, text="复制 32 位管理密钥", command=self.on_copy_key, state="disabled")
        self.btn_copy_key.pack(side=tk.RIGHT, padx=(6, 0))
        self.btn_open_ui = ttk.Button(res_frame, text="打开离线 Web 管理台", command=self.on_open_ui)
        self.btn_open_ui.pack(side=tk.RIGHT)

    def _grid_row(self, parent: ttk.Frame, row: int, label: str, widget: tk.Widget, hint: str = "") -> None:
        ttk.Label(parent, text=label).grid(row=row, column=0, sticky="w", padx=(6, 8), pady=4)
        widget.grid(row=row, column=1, sticky="ew", padx=(0, 8), pady=4)
        if hint:
            ttk.Label(parent, text=hint, style="Sub.TLabel").grid(row=row, column=2, sticky="w", padx=(0, 6), pady=4)

    def _build_tab_basic(self, nb: ttk.Notebook) -> None:
        tab = ttk.Frame(nb, padding=10)
        tab.columnconfigure(1, weight=1)
        nb.add(tab, text="基础与启动")

        cb_time = ttk.Checkbutton(tab, text="自动同步电脑当前 UTC 时间到设备（推荐）", variable=self.sync_time_var)
        cb_time.grid(row=0, column=0, columnspan=3, sticky="w", padx=6, pady=(2, 8))

        self._grid_row(
            tab, 1, "设备名称 (system.name)",
            ttk.Entry(tab, textvariable=self.device_name_var),
            "留空保持默认，1–32 字节",
        )
        self._grid_row(
            tab, 2, "监管区域 (region.country)",
            ttk.Combobox(tab, textvariable=self.region_var, values=REGION_CHOICES),
            "可选择或直接输入 2 位国家码（如 CN/US/JP）",
        )
        self._grid_row(
            tab, 3, "时区 (system.timezone)",
            ttk.Combobox(tab, textvariable=self.tz_var, values=[x[0] for x in TZ_CHOICES]),
            "支持自定义 POSIX TZ 字符串",
        )
        self._grid_row(
            tab, 4, "启动模式 (system.mode)",
            ttk.Combobox(tab, textvariable=self.sys_mode_var, values=[x[0] for x in SYSTEM_MODE_CHOICES], state="readonly"),
            "出厂默认为待命开热点",
        )
        self._grid_row(
            tab, 5, "日志等级 (system.log_level)",
            ttk.Combobox(tab, textvariable=self.log_level_var, values=[x[0] for x in LOG_LEVEL_CHOICES], state="readonly"),
            "重启后生效",
        )

    def _build_tab_rf(self, nb: ttk.Notebook) -> None:
        tab = ttk.Frame(nb, padding=10)
        tab.columnconfigure(1, weight=1)
        nb.add(tab, text="工作模式与无线采集")

        self._grid_row(
            tab, 0, "一键工作模式",
            ttk.Combobox(tab, textvariable=self.work_mode_var, values=[x[0] for x in WORK_MODE_CHOICES], state="readonly"),
            "自动配置采集、存储与网络策略",
        )
        win_frame = ttk.Frame(tab)
        ttk.Label(win_frame, text="静默时长(s)：").pack(side=tk.LEFT)
        ttk.Entry(win_frame, textvariable=self.offline_s_var, width=8).pack(side=tk.LEFT, padx=(0, 14))
        ttk.Label(win_frame, text="热点开窗(s)：").pack(side=tk.LEFT)
        ttk.Entry(win_frame, textvariable=self.window_s_var, width=8).pack(side=tk.LEFT)
        self._grid_row(tab, 1, "定时开窗参数", win_frame, "仅「定时开窗网页取数」模式生效")

        self._grid_row(
            tab, 2, "无线采集预设",
            ttk.Combobox(tab, textvariable=self.rf_preset_var, values=[x[0] for x in RF_PRESET_CHOICES], state="readonly"),
            "可再被下方单协议开关覆盖",
        )

        grid = ttk.LabelFrame(tab, text=" 协议开关覆盖（三态：不更改 / 开启 / 关闭） ", padding=6)
        grid.grid(row=3, column=0, columnspan=3, sticky="ew", padx=4, pady=(8, 0))
        items = [
            ("Wi-Fi 总开关", self.wifi_en_var),
            ("Wi-Fi 2.4 GHz", self.wifi_b24_var),
            ("Wi-Fi 5 GHz", self.wifi_b5_var),
            ("Wi-Fi DFS 信道", self.wifi_dfs_var),
            ("Wi-Fi CSI 采集", self.wifi_csi_var),
            ("BLE 广播扫描", self.ble_en_var),
            ("802.15.4 总开关", self.ieee_en_var),
            ("802.15.4 帧接收", self.ieee_rx_var),
            ("802.15.4 能量检测", self.ieee_ed_var),
        ]
        vals = [x[0] for x in TRISTATE_CHOICES]
        for idx, (lbl, var) in enumerate(items):
            r, c = divmod(idx, 3)
            ttk.Label(grid, text=lbl).grid(row=r, column=c * 2, sticky="w", padx=(6, 4), pady=3)
            ttk.Combobox(grid, textvariable=var, values=vals, state="readonly", width=10).grid(
                row=r, column=c * 2 + 1, sticky="w", padx=(0, 12), pady=3
            )

    def _build_tab_net(self, nb: ttk.Notebook) -> None:
        tab = ttk.Frame(nb, padding=10)
        tab.columnconfigure(1, weight=1)
        nb.add(tab, text="网络、Wi-Fi 与安全")

        self._grid_row(
            tab, 0, "Wi-Fi 模式 (net.mode)",
            ttk.Combobox(tab, textvariable=self.net_mode_var, values=[x[0] for x in NET_MODE_CHOICES], state="readonly"),
            "",
        )
        ap_frame = ttk.Frame(tab)
        ttk.Label(ap_frame, text="名称").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Entry(ap_frame, textvariable=self.ap_ssid_var, width=18).pack(side=tk.LEFT, padx=(0, 10))
        ttk.Label(ap_frame, text="密码").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Entry(ap_frame, textvariable=self.ap_pwd_var, width=16, show="*").pack(side=tk.LEFT, padx=(0, 10))
        ttk.Label(ap_frame, text="信道").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Combobox(
            ap_frame, textvariable=self.ap_ch_var,
            values=["保持默认"] + [str(i) for i in range(1, 12)],
            state="readonly", width=8,
        ).pack(side=tk.LEFT)
        self._grid_row(tab, 1, "SoftAP 热点", ap_frame, "留空沿用 RF-Probe / rfprobe123")

        sta_frame = ttk.Frame(tab)
        ttk.Label(sta_frame, text="SSID").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Entry(sta_frame, textvariable=self.sta_ssid_var, width=18).pack(side=tk.LEFT, padx=(0, 10))
        ttk.Label(sta_frame, text="密码").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Entry(sta_frame, textvariable=self.sta_pwd_var, width=16, show="*").pack(side=tk.LEFT)
        self._grid_row(tab, 2, "主路由器 (STA)", sta_frame, "密码 ≥8 位，不会写入日志")

        bk_frame = ttk.Frame(tab)
        ttk.Label(bk_frame, text="SSID").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Entry(bk_frame, textvariable=self.backup_ssid_var, width=18).pack(side=tk.LEFT, padx=(0, 10))
        ttk.Label(bk_frame, text="密码").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Entry(bk_frame, textvariable=self.backup_pwd_var, width=16, show="*").pack(side=tk.LEFT)
        self._grid_row(tab, 3, "备用路由器", bk_frame, "可选")

        self._grid_row(
            tab, 4, "网页免密直连 (ap.bootstrap)",
            ttk.Combobox(tab, textvariable=self.bootstrap_var, values=[x[0] for x in BOOTSTRAP_CHOICES], state="readonly"),
            "立即生效并持久化",
        )

        priv_frame = ttk.Frame(tab)
        ttk.Label(priv_frame, text="地址").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Combobox(
            priv_frame, textvariable=self.priv_addr_var,
            values=[x[0] for x in PRIVACY_ADDR_CHOICES], state="readonly", width=13,
        ).pack(side=tk.LEFT, padx=(0, 10))
        ttk.Label(priv_frame, text="SSID 脱敏").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Combobox(
            priv_frame, textvariable=self.priv_ssid_var,
            values=[x[0] for x in TRISTATE_CHOICES], state="readonly", width=8,
        ).pack(side=tk.LEFT, padx=(0, 10))
        ttk.Label(priv_frame, text="设备名脱敏").pack(side=tk.LEFT, padx=(0, 4))
        ttk.Combobox(
            priv_frame, textvariable=self.priv_name_var,
            values=[x[0] for x in TRISTATE_CHOICES], state="readonly", width=8,
        ).pack(side=tk.LEFT)
        self._grid_row(tab, 5, "隐私脱敏策略", priv_frame, "")

    def _build_tab_storage(self, nb: ttk.Notebook) -> None:
        tab = ttk.Frame(nb, padding=10)
        tab.columnconfigure(1, weight=1)
        nb.add(tab, text="离线存储与压缩")

        self._grid_row(
            tab, 0, "存储策略预设",
            ttk.Combobox(tab, textvariable=self.storage_preset_var, values=[x[0] for x in STORAGE_PRESET_CHOICES], state="readonly"),
            "一键套用存储参数",
        )
        self._grid_row(
            tab, 1, "离线记录开关 (storage.enabled)",
            ttk.Combobox(tab, textvariable=self.storage_en_var, values=[x[0] for x in TRISTATE_CHOICES], state="readonly"),
            "PSRAM 断电丢失",
        )
        self._grid_row(
            tab, 2, "存储去向 (storage.mode)",
            ttk.Combobox(tab, textvariable=self.storage_mode_var, values=[x[0] for x in STORAGE_MODE_CHOICES], state="readonly"),
            "",
        )
        self._grid_row(
            tab, 3, "自适应压缩 (storage.compression)",
            ttk.Combobox(tab, textvariable=self.compression_var, values=[x[0] for x in COMPRESSION_CHOICES], state="readonly"),
            "支持热切换",
        )
        self._grid_row(
            tab, 4, "HR4 块大小 (storage.block_bytes)",
            ttk.Combobox(tab, textvariable=self.block_bytes_var, values=[x[0] for x in BLOCK_BYTES_CHOICES]),
            "0 为 HR3，可选填 256–65536",
        )
        ttk.Checkbutton(
            tab,
            text="初始化后格式化历史分区（警告：将清空设备内全部历史记录，默认关闭）",
            variable=self.format_history_var,
        ).grid(row=5, column=0, columnspan=3, sticky="w", padx=6, pady=(10, 2))

    def _build_tab_advanced(self, nb: ttk.Notebook) -> None:
        tab = ttk.Frame(nb, padding=10)
        tab.columnconfigure(1, weight=1)
        nb.add(tab, text="高级与批量部署")

        b_frame = ttk.Frame(tab)
        ttk.Entry(b_frame, textvariable=self.bundle_path_var).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=(0, 6))
        ttk.Button(b_frame, text="选择...", command=lambda: self._pick_file(self.bundle_path_var, [("JSON 配置包", "*.json"), ("所有文件", "*.*")])).pack(side=tk.LEFT)
        ttk.Button(b_frame, text="清空", command=lambda: self.bundle_path_var.set("")).pack(side=tk.LEFT, padx=(4, 0))
        self._grid_row(tab, 0, "导入配置包 (settings.json)", b_frame, "恢复任务/目标/Beacon 列表")

        cert_frame = ttk.Frame(tab)
        ttk.Entry(cert_frame, textvariable=self.tls_cert_var).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=(0, 6))
        ttk.Button(cert_frame, text="选择...", command=lambda: self._pick_file(self.tls_cert_var, [("PEM 证书", "*.pem *.crt"), ("所有文件", "*.*")])).pack(side=tk.LEFT)
        ttk.Button(cert_frame, text="清空", command=lambda: self.tls_cert_var.set("")).pack(side=tk.LEFT, padx=(4, 0))
        self._grid_row(tab, 1, "TLS 证书 (cert.pem)", cert_frame, "可选，≤3071 字节")

        key_frame = ttk.Frame(tab)
        ttk.Entry(key_frame, textvariable=self.tls_key_var).pack(side=tk.LEFT, fill=tk.X, expand=True, padx=(0, 6))
        ttk.Button(key_frame, text="选择...", command=lambda: self._pick_file(self.tls_key_var, [("PEM 私钥", "*.pem *.key"), ("所有文件", "*.*")])).pack(side=tk.LEFT)
        ttk.Button(key_frame, text="清空", command=lambda: self.tls_key_var.set("")).pack(side=tk.LEFT, padx=(4, 0))
        self._grid_row(tab, 2, "TLS 私钥 (key.pem)", key_frame, "可选，≤2047 字节")

        ttk.Label(tab, text="自定义附加配置 (key=value，每行一条，支持 # 注释)").grid(
            row=3, column=0, columnspan=3, sticky="w", padx=6, pady=(6, 2)
        )
        self.extra_kv_widget = tk.Text(tab, height=4, font=("Consolas", 9))
        self.extra_kv_widget.grid(row=4, column=0, columnspan=3, sticky="ew", padx=6, pady=(0, 2))

    # --- Helpers ---

    def _pick_file(self, target_var: tk.StringVar, filetypes: list[tuple[str, str]]) -> None:
        p = filedialog.askopenfilename(filetypes=filetypes)
        if p:
            target_var.set(p)

    def _selected_port(self) -> str | None:
        idx = self.port_combo.current()
        if 0 <= idx < len(self.ports):
            return self.ports[idx].device
        return None

    def _append_log(self, msg: str) -> None:
        safe = redact_message(msg)
        ts = time.strftime("%H:%M:%S")

        def _do() -> None:
            self.log_text.configure(state="normal")
            self.log_text.insert(tk.END, f"[{ts}] {safe}\n")
            self.log_text.see(tk.END)
            self.log_text.configure(state="disabled")

        self.root.after(0, _do)

    def _set_progress(self, pct: float, stage: str) -> None:
        def _do() -> None:
            self.progress_var.set(max(0.0, min(100.0, pct)))
            self.stage_var.set(stage)

        self.root.after(0, _do)

    def _set_busy(self, busy: bool) -> None:
        self.busy = busy

        def _do() -> None:
            self.port_combo.configure(state="disabled" if busy else "readonly")
            if busy:
                self.btn_start.configure(text="中止当前操作", state="normal")
                self.btn_apply_only.configure(state="disabled")
            else:
                self.btn_start.configure(text="开始一键安装与设置", state="normal")
                self.btn_apply_only.configure(state="normal")

        self.root.after(0, _do)

    def _collect_profile(self) -> SetupProfile:
        tz_raw = self.tz_var.get().strip()
        tz_val = _value_for(TZ_CHOICES, tz_raw)
        reg_raw = self.region_var.get().strip()
        reg_val = "keep" if reg_raw in ("", "保持默认") else reg_raw.upper()
        blk_raw = self.block_bytes_var.get().strip()
        blk_val = _value_for(BLOCK_BYTES_CHOICES, blk_raw)
        if blk_val == blk_raw and blk_raw not in ("keep", "保持默认"):
            blk_val = blk_raw
        elif blk_raw in ("", "保持默认"):
            blk_val = "keep"
        ch_raw = self.ap_ch_var.get().strip()
        ch_val = "keep" if ch_raw in ("", "保持默认") else ch_raw

        try:
            offline_s = int(self.offline_s_var.get().strip() or "300")
        except ValueError:
            offline_s = 300
        try:
            window_s = int(self.window_s_var.get().strip() or "60")
        except ValueError:
            window_s = 60

        return SetupProfile(
            enabled=self.setup_enabled_var.get(),
            sync_time=self.sync_time_var.get(),
            device_name=self.device_name_var.get().strip(),
            region_country=reg_val,
            timezone=tz_val,
            system_mode=_value_for(SYSTEM_MODE_CHOICES, self.sys_mode_var.get()),
            log_level=_value_for(LOG_LEVEL_CHOICES, self.log_level_var.get()),
            work_mode=_value_for(WORK_MODE_CHOICES, self.work_mode_var.get()),
            offline_s=offline_s,
            window_s=window_s,
            rf_preset=_value_for(RF_PRESET_CHOICES, self.rf_preset_var.get()),
            wifi_enabled=_value_for(TRISTATE_CHOICES, self.wifi_en_var.get()),
            wifi_band24=_value_for(TRISTATE_CHOICES, self.wifi_b24_var.get()),
            wifi_band5=_value_for(TRISTATE_CHOICES, self.wifi_b5_var.get()),
            wifi_dfs=_value_for(TRISTATE_CHOICES, self.wifi_dfs_var.get()),
            wifi_csi=_value_for(TRISTATE_CHOICES, self.wifi_csi_var.get()),
            ble_enabled=_value_for(TRISTATE_CHOICES, self.ble_en_var.get()),
            ieee_enabled=_value_for(TRISTATE_CHOICES, self.ieee_en_var.get()),
            ieee_rx=_value_for(TRISTATE_CHOICES, self.ieee_rx_var.get()),
            ieee_energy=_value_for(TRISTATE_CHOICES, self.ieee_ed_var.get()),
            preset_baseline=dict(self.preset_baseline),
            network_snapshot=dict(self.network_snapshot),
            net_mode=_value_for(NET_MODE_CHOICES, self.net_mode_var.get()),
            ap_ssid=self.ap_ssid_var.get().strip(),
            ap_password=self.ap_pwd_var.get(),
            ap_channel=ch_val,
            sta_ssid=self.sta_ssid_var.get().strip(),
            sta_password=self.sta_pwd_var.get(),
            backup_ssid=self.backup_ssid_var.get().strip(),
            backup_password=self.backup_pwd_var.get(),
            ap_bootstrap=_value_for(BOOTSTRAP_CHOICES, self.bootstrap_var.get()),
            privacy_address=_value_for(PRIVACY_ADDR_CHOICES, self.priv_addr_var.get()),
            privacy_ssid=_value_for(TRISTATE_CHOICES, self.priv_ssid_var.get()),
            privacy_name=_value_for(TRISTATE_CHOICES, self.priv_name_var.get()),
            storage_preset=_value_for(STORAGE_PRESET_CHOICES, self.storage_preset_var.get()),
            storage_enabled=_value_for(TRISTATE_CHOICES, self.storage_en_var.get()),
            storage_mode=_value_for(STORAGE_MODE_CHOICES, self.storage_mode_var.get()),
            storage_compression=_value_for(COMPRESSION_CHOICES, self.compression_var.get()),
            storage_block_bytes=blk_val,
            format_history=self.format_history_var.get(),
            settings_bundle_path=self.bundle_path_var.get().strip(),
            extra_kv_text=self.extra_kv_widget.get("1.0", tk.END).strip(),
            tls_cert_path=self.tls_cert_var.get().strip(),
            tls_key_path=self.tls_key_var.get().strip(),
        )

    def _apply_profile_to_ui(self, p: SetupProfile) -> None:
        self.setup_enabled_var.set(p.enabled)
        self.sync_time_var.set(p.sync_time)
        self.device_name_var.set(p.device_name)
        self.region_var.set("保持默认" if p.region_country == "keep" else p.region_country)
        tz_lbl = p.timezone if p.timezone not in ("keep",) and all(v != p.timezone for _, v in TZ_CHOICES) else _label_for(TZ_CHOICES, p.timezone)
        self.tz_var.set(tz_lbl)
        self.sys_mode_var.set(_label_for(SYSTEM_MODE_CHOICES, p.system_mode))
        self.log_level_var.set(_label_for(LOG_LEVEL_CHOICES, p.log_level))

        self.work_mode_var.set(_label_for(WORK_MODE_CHOICES, p.work_mode))
        self.offline_s_var.set(str(p.offline_s))
        self.window_s_var.set(str(p.window_s))
        self.rf_preset_var.set(_label_for(RF_PRESET_CHOICES, p.rf_preset))
        self.wifi_en_var.set(_label_for(TRISTATE_CHOICES, p.wifi_enabled))
        self.wifi_b24_var.set(_label_for(TRISTATE_CHOICES, p.wifi_band24))
        self.wifi_b5_var.set(_label_for(TRISTATE_CHOICES, p.wifi_band5))
        self.wifi_dfs_var.set(_label_for(TRISTATE_CHOICES, p.wifi_dfs))
        self.wifi_csi_var.set(_label_for(TRISTATE_CHOICES, p.wifi_csi))
        self.ble_en_var.set(_label_for(TRISTATE_CHOICES, p.ble_enabled))
        self.ieee_en_var.set(_label_for(TRISTATE_CHOICES, p.ieee_enabled))
        self.ieee_rx_var.set(_label_for(TRISTATE_CHOICES, p.ieee_rx))
        self.ieee_ed_var.set(_label_for(TRISTATE_CHOICES, p.ieee_energy))

        self.net_mode_var.set(_label_for(NET_MODE_CHOICES, p.net_mode))
        self.ap_ssid_var.set(p.ap_ssid)
        self.ap_pwd_var.set(p.ap_password)
        self.ap_ch_var.set("保持默认" if p.ap_channel == "keep" else p.ap_channel)
        self.sta_ssid_var.set(p.sta_ssid)
        self.sta_pwd_var.set(p.sta_password)
        self.backup_ssid_var.set(p.backup_ssid)
        self.backup_pwd_var.set(p.backup_password)
        self.bootstrap_var.set(_label_for(BOOTSTRAP_CHOICES, p.ap_bootstrap))
        self.priv_addr_var.set(_label_for(PRIVACY_ADDR_CHOICES, p.privacy_address))
        self.priv_ssid_var.set(_label_for(TRISTATE_CHOICES, p.privacy_ssid))
        self.priv_name_var.set(_label_for(TRISTATE_CHOICES, p.privacy_name))

        self.storage_preset_var.set(_label_for(STORAGE_PRESET_CHOICES, p.storage_preset))
        self.storage_en_var.set(_label_for(TRISTATE_CHOICES, p.storage_enabled))
        self.storage_mode_var.set(_label_for(STORAGE_MODE_CHOICES, p.storage_mode))
        self.compression_var.set(_label_for(COMPRESSION_CHOICES, p.storage_compression))
        blk_lbl = p.storage_block_bytes if p.storage_block_bytes != "keep" and all(v != p.storage_block_bytes for _, v in BLOCK_BYTES_CHOICES) else _label_for(BLOCK_BYTES_CHOICES, p.storage_block_bytes)
        self.block_bytes_var.set(blk_lbl)
        self.format_history_var.set(p.format_history)

        self.bundle_path_var.set(p.settings_bundle_path)
        self.tls_cert_var.set(p.tls_cert_path)
        self.tls_key_var.set(p.tls_key_path)
        self.extra_kv_widget.delete("1.0", tk.END)
        if p.extra_kv_text:
            self.extra_kv_widget.insert("1.0", p.extra_kv_text)

        self.network_snapshot = dict(p.network_snapshot)
        self.preset_baseline = dict(p.preset_baseline)

    # --- UI Events ---

    def _clear_result(self, *_args):
        self.last_key = ""
        self.btn_copy_key.configure(state="disabled")
        self.result_var.set("")

    def refresh_ports(self) -> None:
        if self.busy:
            return
        self._clear_result()
        self.ports = list_usb_ports()
        labels = [p.label() for p in self.ports]
        self.port_combo["values"] = labels
        if labels:
            self.port_combo.current(0)
        else:
            self.port_var.set("")
            self.chip_status_var.set("未发现串口")

    def on_browse_fw(self) -> None:
        path = filedialog.askopenfilename(
            title="选择 ESP32-C5 RF Probe 固件",
            filetypes=[("固件或发布包", "*.bin *.zip"), ("二进制固件", "*.bin"), ("发布包", "*.zip"), ("所有文件", "*.*")],
        )
        if not path:
            return
        try:
            fw = inspect_firmware(path)
        except Exception as exc:
            self.firmware = None
            self.fw_path_var.set(path)
            self.fw_info_var.set(f"校验失败：{exc}")
            messagebox.showerror("固件校验失败", str(exc))
            return
        self.firmware = fw
        self.fw_path_var.set(str(fw.path))
        size_mb = fw.size / (1024 * 1024)
        self.fw_info_var.set(
            f"类型：{fw.kind_label()}  |  版本：{fw.version}  |  大小：{size_mb:.2f} MiB  |  SHA-256：{fw.sha256[:16]}…\n{fw.note}"
        )
        if fw.can_full_install:
            self.rb_full.configure(state="normal")
            self.install_mode_var.set("full")
        else:
            self.rb_full.configure(state="disabled")
            self.install_mode_var.set("app_ota")
        if fw.kind == "merged_bin":
            self.rb_app_flash.configure(state="disabled")
            self.rb_app_ota.configure(state="disabled")
        else:
            self.rb_app_flash.configure(state="normal")
            self.rb_app_ota.configure(state="normal")

    def on_probe_chip(self) -> None:
        port = self._selected_port()
        if not port:
            messagebox.showwarning("提示", "请先选择 USB 串口。")
            return
        if self.busy:
            return

        def _work() -> None:
            self.cancel_event.clear()
            self._set_busy(True)
            self._set_progress(15.0, "正在检测芯片...")
            try:
                info = probe_chip(port, log_cb=self._append_log, cancel_event=self.cancel_event)
                msg = f"{info.chip} / {info.flash_size}" + (f" / {info.mac}" if info.mac else "")
                self.root.after(0, lambda: self.chip_status_var.set(msg))
                self._set_progress(100.0, "芯片检测通过")
            except Exception as exc:
                self.root.after(0, lambda: self.chip_status_var.set("检测失败"))
                self._append_log(f"错误：{exc}")
                self._set_progress(0.0, "检测失败")
                self.root.after(0, lambda e=str(exc): messagebox.showerror("芯片检测失败", e))
            finally:
                self._set_busy(False)

        self._clear_result()
        self.worker_thread = threading.Thread(target=_work, daemon=True)
        self.worker_thread.start()

    def on_read_device(self) -> None:
        port = self._selected_port()
        if not port:
            messagebox.showwarning("提示", "请先选择 USB 串口。")
            return
        if self.busy:
            return

        def _work() -> None:
            self._set_busy(True)
            self._set_progress(30.0, "正在从设备读取设置...")
            try:
                st, profile = read_device_into_profile(port)
                self.root.after(0, lambda: self._apply_profile_to_ui(profile))
                self._append_log(f"已从 {port} 读取配置（固件 {st.get('firmware', '?')}）。")
                self._set_progress(100.0, "读取完成")
            except Exception as exc:
                self._append_log(f"读取失败：{exc}")
                self._set_progress(0.0, "读取失败")
                self.root.after(0, lambda e=str(exc): messagebox.showerror("读取设备设置失败", e))
            finally:
                self._set_busy(False)

        self._clear_result()
        self.worker_thread = threading.Thread(target=_work, daemon=True)
        self.worker_thread.start()

    def on_load_template(self) -> None:
        path = filedialog.askopenfilename(filetypes=[("向导模板 JSON", "*.json"), ("所有文件", "*.*")])
        if not path:
            return
        try:
            profile = load_template(path)
            self._apply_profile_to_ui(profile)
            self._append_log(f"已加载配置模板：{path}")
        except Exception as exc:
            messagebox.showerror("加载模板失败", str(exc))

    def on_save_template(self) -> None:
        path = filedialog.asksaveasfilename(defaultextension=".json", filetypes=[("向导模板 JSON", "*.json")])
        if not path:
            return
        profile = self._collect_profile()
        has_secret = bool(profile.ap_password or profile.sta_password or profile.backup_password)
        has_secret |= any(line.partition("=")[0].strip() in SECRET_CONFIG_KEYS
                          for line in profile.extra_kv_text.splitlines())
        include_secrets = False
        if has_secret:
            include_secrets = messagebox.askyesno(
                "敏感信息提示",
                "当前模板包含 Wi-Fi 密码。\n是否将密码一并明文保存到本地模板文件？\n\n选择「否」（推荐）将自动剔除所有密码。",
            )
        try:
            save_template(profile, path, include_secrets=include_secrets)
            self._append_log(f"已保存配置模板：{path}（{'含密码' if include_secrets else '已脱敏'}）")
        except Exception as exc:
            messagebox.showerror("保存模板失败", str(exc))

    def on_reset_wizard(self) -> None:
        self._apply_profile_to_ui(SetupProfile())
        self._append_log("已恢复向导默认设置。")

    def on_start_all(self) -> None:
        if self.busy:
            self.cancel_event.set()
            self._append_log("正在请求中止操作...")
            return
        port = self._selected_port()
        if not port:
            messagebox.showwarning("提示", "请先选择 USB 串口。")
            return
        if not self.firmware:
            messagebox.showwarning("提示", "请先选择要安装的固件文件。")
            return
        mode = self.install_mode_var.get()
        if mode == "full" and not self.firmware.can_full_install:
            messagebox.showerror("不支持全新安装", self.firmware.note)
            return
        erase_nvs = self.erase_nvs_var.get() and mode == "full"
        if erase_nvs:
            if not messagebox.askyesno("确认清除 NVS", "勾选了「清除旧 NVS 配置」，设备现有配置和管理密钥将被擦除。\n确定继续吗？"):
                return
        profile = self._collect_profile()
        if profile.enabled:
            errs = validate_profile(profile)
            if errs:
                messagebox.showerror("配置校验失败", "\n".join(errs))
                return
            if profile.format_history:
                if not messagebox.askyesno("确认格式化历史", "勾选了「初始化后格式化历史分区」，设备内全部历史记录将被清空。\n确定继续吗？"):
                    return

        fw = self.firmware

        def _work() -> None:
            self.cancel_event.clear()
            self._set_busy(True)
            try:
                active_port = flash_firmware(
                    port, fw, mode=mode, erase_nvs=erase_nvs,
                    progress_cb=lambda pct, lbl: self._set_progress(10.0 + pct * 0.55, lbl),
                    log_cb=self._append_log,
                    cancel_event=self.cancel_event,
                )

                self.root.after(0, lambda: self._select_active_port(active_port))
                if profile.enabled:
                    result = provision_device(
                        active_port, profile,
                        log_cb=self._append_log,
                        progress_cb=lambda pct, lbl: self._set_progress(72.0 + pct * 0.28, lbl),
                        cancel_event=self.cancel_event,
                    )
                    self._show_result(result, profile, active_port)
                else:
                    self._set_progress(100.0, "固件烧录完成")
                    self.root.after(0, lambda: self.result_var.set(f"固件 {fw.version} 烧录完成（未执行初始化配置）。"))
                    self.root.after(0, lambda: messagebox.showinfo("完成", "固件烧录完成！"))
            except Exception as exc:
                self._append_log(f"错误：{exc}")
                self._set_progress(0.0, "操作失败")
                self.root.after(0, lambda e=str(exc): messagebox.showerror("安装失败", e))
            finally:
                self._set_busy(False)

        self._clear_result()
        self.worker_thread = threading.Thread(target=_work, daemon=True)
        self.worker_thread.start()

    def on_apply_only(self) -> None:
        if self.busy:
            return
        port = self._selected_port()
        if not port:
            messagebox.showwarning("提示", "请先选择 USB 串口。")
            return
        profile = self._collect_profile()
        errs = validate_profile(profile)
        if errs:
            messagebox.showerror("配置校验失败", "\n".join(errs))
            return
        if profile.format_history:
            if not messagebox.askyesno("确认格式化历史", "勾选了「格式化历史分区」，设备内全部历史记录将被清空。\n确定继续吗？"):
                return

        def _work() -> None:
            self.cancel_event.clear()
            self._set_busy(True)
            try:
                result = provision_device(
                    port, profile,
                    log_cb=self._append_log,
                    progress_cb=self._set_progress,
                    cancel_event=self.cancel_event,
                )
                self._show_result(result, profile)
            except Exception as exc:
                self._append_log(f"错误：{exc}")
                self._set_progress(0.0, "应用设置失败")
                self.root.after(0, lambda e=str(exc): messagebox.showerror("应用设置失败", e))
            finally:
                self._set_busy(False)

        self._clear_result()
        self.worker_thread = threading.Thread(target=_work, daemon=True)
        self.worker_thread.start()

    def _select_active_port(self, port: str) -> None:
        if port and port != self._selected_port():
            self.ports = list_usb_ports()
            self.port_combo["values"] = [p.label() for p in self.ports]
            self.port_var.set(next((p.label() for p in self.ports if p.device == port), ""))
            self.chip_status_var.set("")

    def _show_result(self, result: ProvisionResult, profile: SetupProfile, port: str = "") -> None:
        ver = result.status.get("firmware", "?")
        st = result.status
        scheme = "https" if st.get("httpsRunning") else "http"
        addresses = [st[k] for k in ("apIP", "ip") if st.get(k) and st[k] != "0.0.0.0"]
        connection = "USB 已连接"
        if st.get("web") and addresses:
            connection += "  |  Web IP " + ", ".join(addresses) + f" ({scheme.upper()})"
        summary = (
            f"已完成！固件：{ver}  |  已写入配置：{len(result.applied_keys)} 项  |  "
            f"已校时：{'是' if result.time_synced else '否'}  |  已重启：{'是' if result.rebooted else '否'}\n"
            f"{connection}"
            + ("  |  32 位管理密钥已就绪（点击右侧按钮复制）" if result.key else "")
        )

        def _do() -> None:
            self._select_active_port(result.active_port or port)
            self.last_key = result.key if self._selected_port() else ""
            self.result_var.set(summary)
            self.btn_copy_key.configure(state="normal" if self.last_key else "disabled")
            messagebox.showinfo("安装与设置完成", summary)

        self.root.after(0, _do)

    def on_copy_key(self) -> None:
        if not self.last_key:
            return
        self.root.clipboard_clear()
        self.root.clipboard_append(self.last_key)
        self._append_log("32 位管理密钥已复制到剪贴板。")

    def on_open_ui(self) -> None:
        ui = resolve_offline_ui()
        if not ui:
            messagebox.showerror("未找到界面文件", "未找到离线管理页面 index.html。")
            return
        webbrowser.open(ui.as_uri())


def main() -> None:
    if sys.platform == "win32":
        try:
            ctypes.windll.shcore.SetProcessDpiAwareness(1)
        except Exception:
            pass
    root = tk.Tk()
    FlasherApp(root)
    root.mainloop()


if __name__ == "__main__":
    main()
