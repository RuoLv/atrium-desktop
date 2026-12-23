# Atrium 图标库

[English](ICONS_EN.md)　·　[设计规范](DESIGN.md)　·　[控件库](CONTROLS.md)

Atrium 的每一个图标都来自同一套母版，按同一套规则画，一个含义只对应一个图标。本文定义图标的画法、尺寸、颜色、命名与含义；尺寸档位与图标框的系统规则见[设计规范 §7](DESIGN.md#7-图标)，用到图标的控件见[控件库](CONTROLS.md)。

![Atrium 的图标](images/icons.svg)

## 来源

母版是 `assets/icons/` 下的 SVG，由 Atrium 维护。它们以 [Tabler Icons](https://tabler.io/icons)（MIT，见 `assets/icons/LICENSE`）为起点，按本文的规则调整后收入。不使用图标字体，也不在代码里手写路径：`tools/generate-icons.py` 把母版转换成原生界面（`native/core/render/icon_data.h`）与设置中心（`settings/Atrium.Settings/IconData.cs`）共用的路径数据，并重新生成本页顶部的总览图。

## 风格

- **线性。** 图标是等粗的线，不填色。实心只用于表示“已收藏”这类状态，名字以 `-filled` 结尾并有对应的线性图标（`heart-filled`）；线条画不出的符号（`record`）在母版里注明原因。
- **几何。** 由直线、圆与圆角矩形构成，角为圆角，线端为圆头。不画透视、阴影、渐变与装饰性细节。
- **一个隐喻。** 每个图标只画一件东西；需要修饰时（关闭、禁止、带叉）在右下角加一个小符号，不叠两个主体。
- **同一视觉重量。** 不同形状的图标在同一档图标框中看起来一样大，靠关键线（下一节）而不是外框对齐。

## 网格与关键线

母版画在 24 × 24 的网格上，路径落在 2–22 之内，四周留 2 的安全区。主体按形状取下列关键线之一：

| 关键线 | 24 网格上的尺寸 | 用于 |
| --- | --- | --- |
| 方形 | 18 × 18 | 窗口、设备正面、日历 |
| 圆形 | 直径 20 | 时钟、地球、信息 |
| 竖形 | 16 × 20 | 文件、手机、剪贴板 |
| 横形 | 20 × 16 | 键盘、相机、邮件 |

细节之间的空隙不小于 2，转角圆角 2；修饰符号（右下角的叉、斜杠）用同样的描边。

## 描边与尺寸

母版的描边是 2（24 网格）。绘制时按所在的图标框缩放：活动区为图标的最大墨迹，描边与同档文字同粗。

| 图标框 | 活动区 | 描边 | 用途 |
| --- | --- | --- | --- |
| 12 | 10 | 1.25 | 直径不超过 16 的圆形角标 |
| 16 | 14 | 1.5 | 菜单栏、菜单、按钮与输入框 |
| 20 | 16 | 1.75 | 面板的行、托盘、设置侧栏 |
| 24 | 20 | 2 | 控制中心模块、聚焦搜索、大控件 |
| 32 | 28 | 2.5 | 小组件与控制中心的大图标 |

不在两档之间取中间值；图标不拉伸、不旋转（展开箭头的转动除外）。

## 颜色与状态

- 单色图标跟随所在位置的字色：正文图标用 Text，辅助图标用 Subtext，禁用时用 Faint。
- 选中行与强调色按钮上的图标为白色（OnAccent）。
- 只有功能色的场合使用彩色：勿扰为 Indigo，错误为 Red，充电为 Green；不为装饰上色。
- 应用图标、文件缩略图与照片不属于本图标库，保持各自的颜色。
- 在玻璃上，图标与文字一起按背后的亮度切换深浅（设计规范 §4）。

## 命名

- 小写英文，用连字符分隔，沿用 Tabler 的名字：`folder-open`、`device-desktop`。
- 变体用后缀：`-off`（关闭、禁止或没有，例如 `bell-off`、`world-off`）、`-filled`（实心状态，例如 `heart-filled`）；数字后缀表示同一物件的档位（`volume-1`、`volume-2`）。
- 代码里使用生成的名字：原生为 `Icon::FolderOpen`，设置中心为 `Icon.FolderOpen` 或 XAML 中的 `Icon="FolderOpen"`。

## 含义

下表是图标与含义的唯一对照。新的界面先在这里查找；含义已有图标时必须使用它，不为同一含义再选一个图标，也不把已有图标挪作他用。

### 操作

| 图标 | 含义 |
| --- | --- |
| `x` | 关闭、清除、移除 |
| `check` | 确认、已选中 |
| `plus` | 添加 |
| `minus` | 最小化（台前调度的示意） |
| `square` | 最大化（台前调度的示意） |
| `pencil` | 编辑、重命名 |
| `trash` | 删除 |
| `pin` | 固定 |
| `search` | 搜索 |
| `refresh` | 同步、重新读取、重新扫描 |
| `rotate-clockwise` | 重新启动 |
| `zzz` | 睡眠 |
| `power` | 电源 |
| `lock` | 锁定、需要凭据（加密的 Wi‑Fi） |
| `eye` / `eye-off` | 显示 / 隐藏内容（密码、桌面图标）；`eye` 也表示眼神接触 |
| `settings` | 设置 |
| `dots` | 更多 |
| `grip-vertical` | 拖动排序的握把 |
| `scissors` | 截图 |
| `record` | 屏幕录制 |
| `badge-cc` | 实时字幕 |
| `camera-spark` | 工作室效果（摄像头的画面增强） |
| `user-scan` | 自动取景 |
| `background` | 背景效果 |
| `sparkles` | 增强（需要开启的增强能力，例如增强搜索） |
| `info-circle` | 说明、提示 |

### 方向

| 图标 | 含义 |
| --- | --- |
| `arrow-left` | 返回上一层 |
| `chevron-left` / `chevron-right` | 上一页 / 下一页，进入子页 |
| `chevron-down` | 展开、下拉、下移 |
| `chevron-up` | 收起、上移、托盘中隐藏的图标 |

### 内容

| 图标 | 含义 |
| --- | --- |
| `file` | 文件、文稿 |
| `folder` | 文件夹、文件范围 |
| `folder-open` | 在文件夹中显示 |
| `photo` | 图片 |
| `note` | 文字、便笺 |
| `music` | 音乐、正在播放 |
| `video` | 视频 |
| `clipboard` | 剪贴板 |
| `history` | 最近打开 |
| `inbox` | 中转站 |
| `calendar` | 日历、日期 |
| `clock` | 时间 |
| `calculator` | 计算器、计算结果 |
| `message` | 消息、通知来源 |
| `mail` | 邮件 |
| `list-details` | 全部应用 |
| `heart` / `heart-filled` | 收藏 / 已收藏 |

### 设备与连接

| 图标 | 含义 |
| --- | --- |
| `device-desktop` | 显示器、电脑 |
| `device-laptop` | 笔记本 |
| `device-mobile` | 手机 |
| `device-speaker` | 音箱 |
| `device-gamepad-2` | 手柄 |
| `headphones` | 耳机 |
| `keyboard` | 键盘、输入法 |
| `mouse` | 鼠标 |
| `ballpen` | 触控笔 |
| `usb` | U 盘、可移动设备 |
| `bluetooth` | 蓝牙 |
| `ethernet` | 有线网络 |
| `access-point` | 移动热点 |
| `world` | 网络、互联网、浏览器（示例应用） |
| `world-off` | 没有网络 |
| `vpn` | VPN、虚拟专用网络（远程接入） |
| `plane` | 飞行模式 |
| `bolt` | 充电 |
| `volume` / `volume-2` / `volume-1` / `volume-3` | 音量高 / 中 / 低 / 静音 |
| `sun` | 亮度 |

### 系统与模块

| 图标 | 含义 |
| --- | --- |
| `bell` / `bell-off` | 通知 / 勿扰 |
| `moon` | 深色模式 |
| `leaf` | 节能 |
| `gauge` | 状态栏（系统占用） |
| `cloud` | 云、同步来源 |
| `shield` | 安全、权限 |
| `layout-bottombar` | 任务栏 |
| `layout-navbar` | 菜单栏 |
| `layout-sidebar-right` | 侧边栏 |
| `layout-dashboard` | 小组件 |
| `layout-grid` | 启动台、开始菜单、应用范围 |
| `window-stack` | 台前调度 |
| `app-window` | 窗口、应用 |
| `palette` | 材质 |
| `border-radius` | 形状 |
| `typography` | 设计语言 |
| `user` | 账户 |

### 示意

只在设置中心的场景预览里充当示例应用，不表示界面功能：

| 图标 | 示例 |
| --- | --- |
| `camera` | 相机 |
| `map-pin` | 地图 |
| `shopping-bag` | 商店 |
| `terminal-2` | 终端 |

## 新增图标

1. 在上面的对照表里查找，已有图标表达这个含义时直接使用。
2. 没有时，从 Tabler Icons 选取最接近的线性图标，按本文的网格、关键线与描边检查；需要调整时直接修改 SVG，并在开头用 `<!-- Atrium: … -->` 注释写明改了什么。
3. 把 SVG 放进 `assets/icons/`，文件名按命名规则。
4. 运行 `python3 tools/generate-icons.py`，它同时更新两端的路径数据与本页的总览图。
5. 在对照表里登记含义（中英文两份），与图标一起提交。

`tools/lint.ps1` 会检查：每个母版都在两份对照表里登记、对照表里没有不存在的图标；母版是 24 网格，线性图标的描边为 2、圆头圆角，实心图标以 `-filled` 结尾或在 `Atrium:` 注释里说明；生成的代码与母版一致；代码里引用的图标都存在。
