---
name: 采集数据存储平台
description: 面向机器人采集数据的存储、标注与质检工作台（macOS 平台原生视觉语言）
colors:
  window-backdrop: "#ececee"
  material: "rgba(246, 246, 246, 0.72)"
  material-chrome: "rgb(246, 246, 246)"
  material-raised: "rgba(255, 255, 255, 0.86)"
  bg: "#ffffff"
  bg-sunken: "#f5f5f7"
  material-card: "#ffffff"
  material-card-strong: "#ffffff"
  material-pop: "#ffffff"
  text: "#1d1d1f"
  text-2: "#54545a"
  text-3: "#6b6b70"
  accent: "rgb(0, 88, 224)"
  accent-tint: "rgba(0, 88, 224, 0.1)"
  accent-fill: "#0071e3"
  accent-fill-pressed: "#005bc8"
  accent-selected: "#0b63ce"
  accent-selected-ink: "#ffffff"
  blue: "#0058e0"
  hairline: "rgba(0, 0, 0, 0.1)"
  hairline-strong: "rgba(0, 0, 0, 0.18)"
  control-fill: "#f2f2f2"
  row-hover: "rgba(9, 129, 255, 0.08)"
  tint-green-fg: "#146b2c"
  tint-green-bg: "rgba(27, 122, 52, 0.12)"
  tint-orange-fg: "#8a5200"
  tint-orange-bg: "rgba(138, 82, 0, 0.12)"
  tint-red-fg: "#c4271b"
  tint-red-bg: "rgba(196, 39, 27, 0.1)"
  tint-blue-fg: "#0058e0"
  tint-blue-bg: "rgba(0, 88, 224, 0.1)"
  tint-gray-fg: "#54545a"
  tint-gray-bg: "rgba(0, 0, 0, 0.06)"
  brand-surface: "#1d1d1f"
typography:
  largeTitle:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "26px"
    fontWeight: 400
    lineHeight: 1.23
    letterSpacing: "0.0085em"
  title1:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "22px"
    fontWeight: 400
    lineHeight: 1.27
    letterSpacing: "-0.0118em"
  title2:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "17px"
    fontWeight: 400
    lineHeight: 1.29
    letterSpacing: "-0.0253em"
  title3:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "15px"
    fontWeight: 400
    lineHeight: 1.33
    letterSpacing: "-0.0153em"
  headline:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "13px"
    fontWeight: 600
    lineHeight: 1.38
    letterSpacing: "-0.0062em"
  body:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "13px"
    fontWeight: 400
    lineHeight: 1.46
    letterSpacing: "0.0046em"
  callout:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "12px"
    fontWeight: 400
    lineHeight: 1.42
    letterSpacing: "0"
  footnote:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "11px"
    fontWeight: 400
    lineHeight: 1.36
    letterSpacing: "0.0055em"
  caption:
    fontFamily: '-apple-system, BlinkMacSystemFont, "SF Pro Text", "Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei", system-ui, sans-serif'
    fontSize: "10px"
    fontWeight: 500
    lineHeight: 1.3
    letterSpacing: "0.012em"
  mono:
    fontFamily: 'ui-monospace, "SF Mono", "Cascadia Mono", Consolas, monospace'
    fontSize: "13px"
    fontWeight: 400
    lineHeight: 1.46
    letterSpacing: "0"
rounded:
  button: "4px"
  control: "5px"
  control-large: "7px"
  chip: "4px"
  card: "10px"
  pop: "12px"
  pill: "999px"
spacing:
  base: "4px"
  s1: "4px"
  s2: "8px"
  s3: "12px"
  s4: "16px"
  s6: "24px"
  card-padding: "18px 20px"
  table-cell: "8px 12px"
components:
  button-primary:
    backgroundColor: "{colors.accent-fill}"
    textColor: "#ffffff"
    rounded: "{rounded.control}"
    padding: "5px 14px"
    minHeight: "26px"
    typography: "{typography.body}"
  button-primary-pressed:
    backgroundColor: "{colors.accent-fill-pressed}"
    textColor: "#ffffff"
    rounded: "{rounded.control}"
  button-secondary:
    backgroundColor: "{colors.material-card}"
    textColor: "{colors.text}"
    rounded: "{rounded.control}"
    padding: "5px 14px"
    minHeight: "26px"
    typography: "{typography.body}"
  button-link:
    backgroundColor: "transparent"
    textColor: "{colors.blue}"
    rounded: "0"
    padding: "0"
    typography: "{typography.body}"
  input:
    backgroundColor: "{colors.bg}"
    textColor: "{colors.text}"
    rounded: "{rounded.control}"
    padding: "6px 10px"
    minHeight: "26px"
    typography: "{typography.body}"
  card:
    backgroundColor: "{colors.material-card}"
    textColor: "{colors.text}"
    rounded: "{rounded.card}"
    padding: "18px 20px"
    boxShadow: "0 1px 3px rgba(0, 0, 0, 0.12)"
  chip:
    backgroundColor: "{colors.tint-gray-bg}"
    textColor: "{colors.tint-gray-fg}"
    rounded: "{rounded.chip}"
    padding: "1px 8px"
    typography: "{typography.body}"
  nav-item:
    backgroundColor: "transparent"
    textColor: "{colors.text-2}"
    rounded: "{rounded.control}"
    padding: "8px 12px"
    typography: "{typography.body}"
  nav-item-active:
    backgroundColor: "{colors.accent-selected}"
    textColor: "{colors.accent-selected-ink}"
    rounded: "{rounded.control}"
    padding: "8px 12px"
    typography: "{typography.body}"
  stat:
    backgroundColor: "{colors.material-card}"
    textColor: "{colors.text}"
    rounded: "{rounded.card}"
    padding: "16px 18px"
    boxShadow: "0 1px 3px rgba(0, 0, 0, 0.12)"
  dialog:
    backgroundColor: "{colors.material-raised}"
    textColor: "{colors.text}"
    rounded: "{rounded.pop}"
    padding: "20px 22px"
    boxShadow: "0 10px 30px rgba(0, 0, 0, 0.18), 0 2px 6px rgba(0, 0, 0, 0.1)"
  sidebar:
    backgroundColor: "{colors.material}"
    textColor: "{colors.text}"
    width: "220px"
    typography: "{typography.body}"
  toolbar:
    backgroundColor: "{colors.material}"
    textColor: "{colors.text}"
    height: "52px"
---

# Design System: 采集数据存储平台

## Overview

**Creative North Star: “平台原生台”**

这台内部工程平台不再是一张纸，而是**运行在 macOS 上的一个窗口**：左侧一条半透明的
导航栏，顶部一条贴顶工具栏，中间一块不透明的内容面，卡片从面上浮起一档，弹层浮得更高。
没有装饰性插画、没有渐变、没有第二强调色；层次全部由「材质 / 不透明面 / 真阴影」三级
锚定，强调色只有系统蓝一枚。

这是对「纸面工作台」的**整体替换**，不是润色：纸底、陶土强调、编辑衬线、平贴无投影的
卡片全部退场。保留下来的是与视觉无关的工程契约——信息架构、密度、断点、动效预算与
无障碍——它们在新世界里一字未改，见 `web/SPEC_P6.md`。

**Key Characteristics:**
- 两种面：**材质**（半透明 + 模糊，只给 chrome）与**不透明面**（内容卡片、输入、弹层底）。
- 强调色只有系统蓝一枚，取自 `macos_ui` v2.2.3 的 `getPrimaryColor` 实测值，不是 iOS 的 #007AFF。
- 全站一套系统无衬线栈；标题与正文只在字号 / 字重 / 字距上分层，没有衬线。
- 三级真阴影：卡片浮起一档、弹层浮在两档、抽屉带边缘投影。
- 九档字阶 26 / 22 / 17 / 15 / 13 / 13 / 12 / 11 / 10，全部有令牌。
- 动效只解释状态变化，只动 transform / opacity，单次 ≤300ms；三套降级随每个特性交付。

## 世界替换说明（旧 → 新，为什么反转）

旧世界「纸面工作台」有三条硬禁令，新世界全部**反转**。反转不是审美偏好，每条都有可验证的
原因；写在这里是因为**没有原因的静默反转会在后续迭代里被"改回去"**。

| 旧规则 | 新规则 | 反转原因 |
|---|---|---|
| **No Glass**：全站禁用 `backdrop-filter`，层级靠纸色与发丝线 | **材质分层**：chrome 用 `backdrop-filter: blur(20px) saturate(180%)`，内容卡片不透明 | 新世界以材质为核心手段，窗口的"导航栏 / 工具栏"本来就是盖在内容上的半透明层。但旧禁令里有一条是对的——内容面上不该有玻璃——所以限定：**材质只用于 chrome，内容卡片一律不透明**（见 §Material）|
| **One Accent（陶土）**：单一陶土强调，三档明度 | **系统蓝单强调**：`rgb(0,88,224)` / `rgb(29,151,255)` | 平台原生：强调色必须与系统一致，否则控件与系统对话框并排时色相打架。取值来自 `macos_ui` 实测而**不是** iOS 的 #007AFF——参考库实测值更饱和。仍然只有一个强调色，只是这枚颜色换了身份 |
| **Flat Card**：卡片无投影，只靠 1px 发丝线与纸色区分 | **真阴影三级**：`--shadow-card` / `--shadow-pop` / `--shadow-drawer` | macOS 用阴影表达"浮起层级"，平面卡片在这个语言里读起来像"还没加载完的占位"。阴影是**层级信号**，不是装饰：卡片浮一档、弹层浮两档、抽屉带边缘投影，三档之外不新增 |
| **编辑衬线**：标题用 Iowan/Palatino/宋体 | **系统无衬线**：删除 `--font-display`，全部走 `--font-ui` | macOS 平台语言里没有衬线标题档；两套字体栈并存会让中英混排的字重与基线打架 |
| **平纸层级**：纸面 < 凹陷纸色 < 纸片 < 弹层 | **四级层级**：窗口底 < 内容面 < 卡片 + 淡阴影 < 弹层 + 深阴影 | 层级从"颜色深浅"换成"材质 + 阴影"，因为颜色深浅在深色模式下会失效（深色里越"深"不等于越"低"）|

## 来源与主动偏离

**数值来源：`3rdparty/macos_ui-dev` v2.2.3 源码实测，非推测。** 已核对的具体项：
`kTitleBarHeight = 28.0`、`_kToolbarHeight = 52.0`、`_kToolbarItemWidth = 32.0`、
控件圆角 mini/small `2` / regular `5` / large `7`、按钮默认 `BorderRadius 4`、
`MacosTypography` 字阶（largeTitle 26 / ls +0.22、title1 22 / ls -0.26、title2 17 / ls -0.43、
title3 15 / ls -0.23、headline 13 / ls -0.08 / w700、body 13 / ls +0.06）、
`getPrimaryColor` = 浅 `rgb(0,88,224)` / 深 `rgb(29,151,255)`。

**以下是主动偏离参考库的四项，偏离之处同样有据可查：**

1. **对比度：参考库不达标，本套全部提升到 ≥4.5:1。** 参考库次级文字实测 3.4–4.5:1，
   放进 13px 正文就掉出 WCAG AA。本套把三档文字重新取色（浅 `--text` 16.83:1 /
   `--text-2` 7.52:1 / `--text-3` 5.30:1），并把 `prefers-contrast: more` 下的
   `--text-2`、`--text-3` 合并进 `--text`。
2. **选中色改为不透明。** 参考库 `getActiveColor` 是 `rgba(9,129,255,.749)`，
   叠白后实底 `rgb(71,161,255)`，白字仅 **2.69:1**（Lead 裁决 1，独立复算）。
   本套改为不透明 `#0B63CE`（白字 5.69:1）/ `#1669E5`（白字 5.02:1）。
   半透明选中是**不可回归项**，见 §Colors。
3. **无壁纸，改用 `--window-backdrop` 等效底。** macOS 材质的物理前提是背后有壁纸可模糊；
   Web 端没有壁纸，材质直接叠在纯白内容面上会合成出 `rgb(249,249,249)`，与白底只差 6 级，
   侧栏与内容糊成一片。改用显式的窗口等效底建立层级，见 §Material。
4. **主按钮不用渐变（Lead 裁决 2）。** 渐变不是 macOS 语言的一部分，且会多出一层不可对账
   的颜色。`--accent-fill-top` / `--accent-fill-bottom` 仅为兼容旧引用保留同值，
   新代码一律用 `--accent-fill`。

另有一项来自裁决 3、与参考库实测一致而非偏离：按钮圆角按控件尺寸分档
（mini 2 / small 2 / regular 5 / large 7），`--radius-button: 4px` 只作"未指定尺寸"的兜底。

## Colors

两种中性面 + 一枚系统蓝 + 五组成对状态色。没有第二品牌色，没有装饰性渐变。

### Primary（系统蓝）

- **强调（Accent）** `rgb(0, 88, 224)`（深色 `rgb(29, 151, 255)`）：填充、描边、焦点环、
  开关底色、`:selection`。**不用于正文文字。**
- **链接蓝（Blue）** `#0058e0`（白底 6.05:1；深色 `#3d9bff`）：正文级链接与可点击图标。
- **实心底（Fill）** `#0071e3`（白字 4.70:1）/ 深色 `#0070e8`（白字 4.68:1）：主按钮底。
  按下态 `--accent-fill-pressed` 浅 `#005bc8` / 深 `#0070ec`。
- **选中填充（Selected）** `#0b63ce`（白字 5.69:1）/ 深色 `#1669e5`（白字 5.02:1）：
  侧栏选中项、顶栏分段控件选中项。两档都是**不透明 hex**，不写 alpha。
- **失焦窗（Inactive）** 浅 `rgb(190,190,190)` / 深 `rgba(100,100,100,.625)`：
  窗口失焦时的强调色。**这两档只给"窗口不在前台"用，不作为普通禁用态。**

**The Opaque Selection Rule.** 选中态的底**必须不透明**，文字**必须是 `#ffffff`**。
参考库原半透明取值 `rgba(9,129,255,.749)` 叠白后实底 `rgb(71,161,255)`，白字只有
**2.69:1**，这是复算过的失败组合；看到任何 `rgba(...)` 出现在 `--accent-selected` 上，就是回归。选中项也不改用墨字——墨字能过对比度，
但会把选中重量削掉一档。

**The One Accent Rule.** 蓝在任何一屏的覆盖率低于 10%。它只标记当前项、主操作、焦点与选区。
当它出现在整块背景、图标底色或装饰性光晕上，就是误用（登录品牌面 `--brand-surface` 是
深墨实底，不是蓝底）。

**The No Gradient Rule.** 全站不写渐变：按钮、品牌面、图表都不用。`--brand-gradient` 已删除
（零消费方）。需要"更深一档"时用已有的令牌档位，配方外自造。

### Neutral

- **窗口等效底（Window Backdrop）** `#ececee` / 深 `#161618`：`.app` 的底，
  材质唯一的"可被模糊的下层"。它只出现在 chrome 身后，不进内容卡片。
- **内容面（bg）** `#ffffff` / 深 `#1e1e1e`：`.main-col` 的不透明实底。
- **凹陷面（bg-sunken）** `#f5f5f7` / 深 `#2a2a2c`：代码块、内嵌面板。
  注意表头**不再**铺凹陷色（见 §Components）。
- **卡片面（material-card）** `#ffffff` / 深 `#28282a`；面板实底
  （`material-card-strong`）`#ffffff` / 深 `#2c2c2e`。
- **正文** `#1d1d1f`（16.83:1）/ 深 `#f5f5f7`（15.31:1）。
- **次级文字** `#54545a`（7.52:1）/ 深 `#b0b0b6`（7.73:1）：说明、字段标签。
- **三级文字** `#6b6b70`（白底 5.30:1；落在侧栏/顶栏材质合成底 `rgb(247,247,247)` 上 4.95:1，
  这是该档的真实下限）/
  深 `#a0a0a6`（6.41:1）：占位符、最弱提示。
- **发丝线** `rgba(0,0,0,.10)` / 强 `rgba(0,0,0,.18)`；深色 `rgba(255,255,255,.12)` / `.22`。
- **行悬停** `rgba(9,129,255,.08)` / 深 `rgba(10,132,255,.12)`：只换底色，不位移。
- **控件填充** `#f2f2f2`（hover `#e8e8ea`）/ 深 `#3a3a3c`（hover `#48484a`）。

### Semantic

状态色永远成对：tint 底 + 同色相文字，文字在**最差落底**上 ≥4.5:1。

对比度由本文档用 WCAG 相对亮度公式独立复算（tint 半透明，先按落底合成再算）。`tokens.css` 的注释数字有若干无法复现，一律以下表为准。

| 组 | 浅色文字 / 底 | 卡片面 | 凹陷面 | 深色文字 / 底 | 卡片面 |
|---|---|---|---|---|---|
| 成功 | `#146b2c` / `rgba(27,122,52,.12)` | 5.62 | 5.18 | `#34c759` / `rgba(52,199,89,.18)` | 4.74 |
| 警告 | `#8a5200` / `rgba(138,82,0,.12)` | 5.35 | 4.93 | `#ff9f0a` / `rgba(255,159,10,.18)` | 5.04 |
| 危险 | `#c4271b` / `rgba(196,39,27,.10)` | 4.89 | **4.50** | `#ff847d` / `rgba(255,105,97,.16)` | 4.93 |
| 信息 | `#0058e0` / `rgba(0,88,224,.10)` | 5.18 | 4.77 | `#5aabff` / `rgba(61,155,255,.16)` | 4.80 |
| 中性 | `#54545a` / `rgba(0,0,0,.06)` | 7.52 | — | `#b0b0b6` / `rgba(255,255,255,.10)` | — |

浅色判据是两张落底面：卡片 `#ffffff` 与凹陷 `#f5f5f7`。**最差组合是危险 × 凹陷 = 4.50:1**，
刚好压在线上；放到材质合成底（`rgb(247,247,247)`）会更低（约 4.45:1）。因此危险胶囊
**只允许出现在卡片面上**，不要放进凹陷底（代码块、内嵌面板）或材质面里。

**The Paired Tint Rule.** tint 底与同色相文字必须成对出现；禁止 tint 配正文墨。
判据永远是**最差落底**：浅色取凹陷 `#F5F5F7`，深色取卡片面 `#28282A`。
按内容底 `#1E1E1E` 算是会漏的——原来的 `#3d9bff`(4.02:1) 与 `#ff6961`(4.12:1)
就是这样漏过去的，现在按卡片面重新取色。新增任何状态色，先把它放进卡片面算一遍。

**The Color Is Not State Rule.** 状态禁用只靠颜色：胶囊文字本身要写出状态词，
危险操作要有文字确认。

## 字体与字阶（Typography）

**UI Font:** `--font-ui` = `-apple-system, BlinkMacSystemFont, "SF Pro Text",
"Segoe UI Variable Text", "Segoe UI", "Noto Sans CJK SC", "PingFang SC", "Microsoft YaHei",
system-ui, sans-serif`
**Mono Font:** `--font-mono` = `ui-monospace, "SF Mono", "Cascadia Mono", Consolas, monospace`

**Character:** 不加载 Web Font，全站一套系统无衬线栈。层级靠字号、字重、字距三件事，
不靠字体家族切换。中文回落到 Noto Sans CJK / 苹方 / 微软雅黑，与拉丁部分同属无衬线。

### 九档字阶（`--type-<name>-{size,lh,ls,weight}`）

| 档 | size | line-height | letter-spacing | weight | 用途 |
|---|---|---|---|---|---|
| largeTitle | 26px | 1.23 | +0.0085em | 400 | 页面 `h1`、统计数值、品牌 |
| title1 | 22px | 1.27 | −0.0118em | 400 | 鉴权页标题；`h1` 在 ≤640px 的缩放 |
| title2 | 17px | 1.29 | −0.0253em | 400 | 侧栏品牌、面板小标题 |
| title3 | 15px | 1.33 | −0.0153em | 400 | 卡片 `h2`、页内小节（字重走 `--type-title3-weight`，不在规则里写死） |
| headline | 13px | 1.38 | −0.0062em | 600 | 行标题、强调值 |
| body | 13px | 1.46 | +0.0046em | 400 | 正文、表格、表单值、按钮 |
| callout | 12px | 1.42 | 0 | 400 | 辅助说明、时间戳、表头 |
| footnote | 11px | 1.36 | +0.0055em | 400 | 兜底说明、表头（`--type-micro-size`）、角标 |
| caption | 10px | 1.3 | +0.012em | 500 | 仅装饰性分组标签，**不承载正文与操作说明** |

**The 13px Floor Rule.** 正文是 13px（macOS 原值，不是从 64px 版面反推的比例值）。
中文承载**信息与操作说明**的文字不低于 13px；看到正文、字段标签或按钮文字用 12px 或更小，
就是错的。12px 的 callout 与 11px 的 footnote 只允许出现在辅助说明、时间戳、表头这类
"看一眼即可、不是主读路径"的位置；10px 的 caption 只允许出现在纯装饰分组标签上。

**The Micro Letter-Spacing Rule.** 眉标字距固定 `--type-micro-ls: 0.06em`。
不用 0.1em：5 个中文字在 11px 下加 0.1em 会推过一行边界折行（Lead 裁决 4）。
`--type-micro-size` 是 **11px**，跟 footnote 同档，不跟 caption 的 10px。

**The No Display Font Rule.** `--font-display` 已删除。任何地方出现衬线字体家族、
"serif" 关键字或第二个字体栈，都是旧世界残留。

**The Tabular Rule.** 时间码、统计数字、版本号、ID 必须等宽或 `tabular-nums`，
右对齐。`.num`、`.mono`、`.unit` 三个类承担这件事。

## Material（材质与窗口等效底）

材质是本世界的核心手段，也是唯一一处需要性能约束的设计决定。

### 配方
- **chrome 材质**：`background: var(--material)`（浅 `rgba(246,246,246,.72)` /
  深 `rgba(48,48,50,.82)`）+ `backdrop-filter: var(--material-blur)`
  （`blur(20px) saturate(180%)`）。
- **弹层材质**：`--material-raised`（浅 `rgba(255,255,255,.86)` /
  深 `rgba(50,50,52,.88)`）+ 同一 blur + `--shadow-pop`。
- **不透明等效色**：`--material-chrome`（浅 `rgb(246,246,246)` / 深 `rgb(43,43,45)`）
  是同一块材质在窗口底上的合成实底，供 `@supports` 兜底与 reduced-transparency 使用。

### 窗口等效底（`--window-backdrop`）

**为什么需要它。** macOS 材质的物理前提是"底下有一张壁纸可被模糊"。Web 端没有壁纸：
若把半透明侧栏直接叠在纯白内容面上，合成结果是 `rgb(249,249,249)`，与白底只差 **6 级**，
侧栏与内容区在视觉上糊成一片——材质不但没建立层级，反而制造了一条看不清的接缝。

**推导。** 于是显式提供一个"壁纸的位置"：`.app` 铺 `--window-backdrop`，侧栏与顶栏
半透明地盖在它上面，内容区（`.main-col`）再铺不透明 `--bg` 盖在最上层。层级变成
**窗口底（浅 `#ececee` / 深 `#161618`） < 内容白 `#ffffff` / `#1e1e1e`**，
材质有了可对比的落底，chrome 与内容区才分得开。

**深色为什么换值而不是同值复用。** 深色下材质若直接叠在 `#1E1E1E` 内容面上，
半透明底与内容面只差 7 级，侧栏与内容区糊成一片（实测）。所以深色把窗口底压到
`#161618`、材质提到 `rgba(48,48,50,.82)`，在窗口底上合成出 `--material-chrome` =
`rgb(43,43,45)`；`.sidebar` 与 `.topbar` 因此在深色下同样读得出来。
把 `--window-backdrop` 改回 `#1E1E1E` 或把材质改回参考库的 0.72 都会让这条界线消失。

**The Backdrop Is Not Wallpaper Rule.** `--window-backdrop` 是接口，不是壁纸功能：
不支持用户自定义图片，不允许在它上面叠加装饰（光晕、纹理、渐变）。它只负责让材质有落底。

### 材质用途边界（The Material Budget Rule）

| 层 | 允许材质？ | 说明 |
|---|---|---|
| 侧栏、顶栏 | ✅ `--material` | chrome，内容从其下滚过 |
| 弹层 / 设置面板 / 对话框 | ✅ `--material-raised` | 浮在内容上，材质 + `--shadow-pop` |
| 登录场景底 | ✅ `--material` | 整屏 chrome |
| **内容卡片 / 统计卡 / 时间轴面板 / 右栏面板** | ❌ 一律 `--material-card(-strong)` 实底 | 覆盖的是静态内容，模糊没有收益，还叠加合成开销 |
| **视频帧上的标签条带（`.cam-label`）** | ❌ 静态 `rgba(0,0,0,.7)` | 每帧重算模糊是同屏最贵的操作 |

**标注工作台的预算：同屏 `backdrop-filter` ≤4 层**——顶栏 1 + 时间轴包层 1 + 相机控制条 1
（相机标签条带用静态 `rgba(0,0,0,.7)`，**不参与**；工作台里刻意不给 `.publish-review-card`
加 blur），且**不作用于视频帧重绘区**。
工作台里刻意不给 `.publish-review-card` 加 blur，把预算留给顶栏与相机控制条；
静态卡片靠 `--shadow-pop` 就能浮起一档。看到工作台里新增一层 backdrop-filter，
先问它覆盖的区域是否每帧都在变；答案是"是"就不加。

**The Two-Surface Rule.** 只有两种面：材质面（有 alpha + blur）与不透明面。
"半透明但没有模糊"不允许——那是不透明的反例也是材质的反例，会透出下层文字。
浏览器不支持 `backdrop-filter` 时，`@supports not` 把 `--material` 换成
`--material-chrome`，层次仍在、可读性优先。

## Elevation & Depth（三级真阴影）

三级阴影是层级**信号**，不是装饰。任何新的"浮起"都需要先落到这三档之一，
不允许自造第四档，也不允许调大模糊半径来"更明显"。

| 档 | 令牌 | 浅色 | 深色 | 用在哪 |
|---|---|---|---|---|
| 1 | `--shadow-card` | `0 1px 3px rgba(0,0,0,.12)` | `0 1px 3px rgba(0,0,0,.48)` | 内容卡片、统计卡、时间线条目、时间轴面板 |
| 2 | `--shadow-pop` | `0 10px 30px rgba(0,0,0,.18), 0 2px 6px rgba(0,0,0,.10)` | `0 12px 34px rgba(0,0,0,.56), 0 2px 8px rgba(0,0,0,.40)` | 对话框、设置面板、发布评审卡、登录卡 |
| 3 | `--shadow-drawer` | `0 8px 32px rgba(0,0,0,.22), 0 1px 3px rgba(0,0,0,.12)` | `0 10px 38px rgba(0,0,0,.62), 0 1px 3px rgba(0,0,0,.45)` | 移动端侧栏抽屉（≤900px，见 `shell.css`） |

数值与 `tokens.css` 的 `--shadow-card` / `--shadow-pop` / `--shadow-drawer` 逐字一致；
改值必须改令牌，文档里的表只是它的副本。

**层级顺序**：窗口底 < 内容面 < 卡片（+ 淡阴影 + 发丝线）< 弹层（+ 深阴影）。

**The Shadow Earns Its Rank Rule.** 阴影分级对应可交互层级：卡片永远只用 1 档。
给普通内容卡片套 `--shadow-pop` 是错的——它会让静态内容读起来"可关闭"。
深色下阴影必然加重（浅色阴影在黑底上不可见），所以三档在深色各有一套值，**不复用浅色**。

**The Flat Is Gone Rule.** 卡片不再靠 1px 发丝线单独立住。`.card` 的完整配方是
**不透明面 `--material-card` + 1px `--hairline` 边 + `--radius-card` 10px + `--shadow-card`**；
发丝线是边界，不是层级手段。只有边框没有 `--shadow-card` 的卡片属于旧世界残留。

## Layout

220px 固定侧栏 + 可收缩主列；主列最大宽度 1280px、左右留白 20px
（标注工作台放开版心宽度吃满视口）。侧栏可折叠到 68px（只留图标）。
侧栏尺寸来自参考库（min 180 / start 220 / max 400），`--sidebar-w: 220px`。

页面级节奏是 **4px 基数**：`--space-1..6` = 4 / 8 / 12 / 16 / 24；卡片内边距 18–20px，
区块间距 16px，表格单元格 `8px 12px`（`--space-2 --space-3`）。

标注工作台保持双列仪器台布局：左列相机 + 时间轴吃满剩余高度，右列
`clamp(300px, 24vw, 360px)`，工作台高度 `calc(100vh - var(--top-bar-h) - 20px - 24px)`。
数据包表仍用容器查询按内容宽度收敛列集。

**断点契约（不可违反）**：全局布局只允许 `640px`（紧凑手机）、`720px`（功能性单列）、
`900px`（中宽：侧栏转抽屉、统计卡 2 列、工作台单列）。唯一组件级例外是标注工作台的
`1180px`（双列→单列 + 粘性命令条，粘滞偏移用 `--top-bar-h`），不得复用为第四档系统断点。

**工具栏与控件尺寸**（参考库实测）：`--top-bar-h: 52px`（`_kToolbarHeight`，同时是
`.topbar` 硬高度、`.wb-bar` 粘滞偏移与工作台视口扣减项，**只能有一个来源**）；
`--toolbar-item-w: 32px`；控件高度三档 `26 / 32 / 40`（`--control-h-small` /
`--control-h` / `--control-h-large`）。

## 窄屏与触屏改编（2026-12-07 补）

窄屏不是"把 11 列压进 390px"，而是换一种读法。下面每条都对应一次实测失败，
写在这里是因为**没有原因的静默简化会在后续迭代里被改回去**（改回去的表现是：
列又被塞回来、`·` 分隔符串回一整段、弹层又挂回顶栏里）。

| 改动 | 不这样做会怎样（实测） |
|---|---|
| **≤640px 数据包表改成"一条记录两列网格"**：勾选列 + 内容列；标题行（名称 + 匹配版本）→ 元数据逐字段成行 → 操作行；表头视觉隐藏（`clip-path`，结构保留给读屏） | fixed 布局下 390px 只剩 名称 102px + 版本 82px + 操作 84px，名称折成两行、元数据挤成一团；320px 更会逐字竖排 |
| **二级行在手机上逐字段成行**（`.package-sub-field`，分隔符 `.package-sub-sep` 隐藏） | 一整段"最新 v3 · 设备 … · 发布 …"折行后每行只落两个词，扫读不到字段名 |
| **顶栏 ≤640px 两行网格**：项目切换独占首行，连接与账号在次行；两个操作按钮图标化（44px），完整名称进 `.visually-hidden` | 三项并排会把项目名压成"项目:测"、退出登录截成"退出…"（390px 与 320px 均实测） |
| **≤640px 顶栏 `position: static`（不粘顶）** | 两行顶栏 111px = 844px 视口的 13%，粘顶等于把 13% 永久让给身份与出口；手机的导航出口是汉堡 |
| **连接配置弹层 `createPortal` 到 `body`** | `.topbar` 是 sticky + `backdrop-filter`（自建合成层 + `contain: paint`），弹层留在里面时从顶栏底缘展开的部分被裁掉一半 |
| **分段控件（.seg）槽体横向滚动、分段 `white-space: nowrap`** | 四段中文标签在 320–390px 折行，槽体被撑高且同控件内行高不齐 |
| **触屏档汉堡 44px（`pointer: coarse`，不再只在 ≤640 生效）** | 平板/触屏笔记本在 >900px 仍走桌面外壳，34px 的汉堡落在 WCAG 2.5.5 之下 |
| **触屏勾选命中框 44px + `box-sizing: border-box`，且名称格必须显式落在内容列** | 44px 宽 + 14px padding 会算成 72px，命中框溢出到名称格下面，手指点在框右半点到的是链接（实测 tap 被 `col-name` 拦截） |
| **抽屉 `min(--sidebar-w, 82vw)` + `env(safe-area-inset-*)`；`index.html` 加 `viewport-fit=cover`** | 220px 在 320px 机上吃掉 69% 视口；没有 `viewport-fit=cover` 时 `env()` 恒为 0，安全区形同虚设 |

**The Restack Is Not Shrink Rule.** 窄屏改编只准改读法（重排、分字段、图标化），
不准删字段、不准删操作、不准另起一套信息架构。被隐藏的列必须在二级行里仍可读到，
图标的按钮必须仍有可访问名称。

**触屏目标的唯一判据是输入方式。** `pointer: coarse` 决定命中目标，`max-width` 只决定
排布。平板横向 1024px 仍是桌面排布，但命中目标必须 44px；手机竖向 390px 两者都成立。

## Motion

沿用旧世界已经验证过的令牌与边界，不因换肤而放宽：

- UI 动效 **≤300ms**，只动 `transform` / `opacity`；颜色与边框类状态即时切换，不做过渡。
- 令牌：`--dur-value` 120 / `--dur-press` 160 / `--dur-fast` 150 / `--dur-panel` 220 /
  `--dur-enter` 240；`--stagger-step` 40ms。所有取值都 ≤300ms，没有第五档——新动效先选档位，
  再写实现。
- 缓动只从两枚取：`--ease-out`（macOS decelerate，出场/展开）、
  `--ease-press`（macOS accelerate，按压变形）。
- 卡片入场 240ms、40ms 步进（最多前 6 个）；侧栏折叠是**结构性布局变更**，即时切换，
  不做 width 过渡；抽屉 220ms、设置面板 `--dur-panel` + `@starting-style`。
- 按压反馈在 `pointer-down`（`scale(.97)`，100ms）；hover 只在
  `@media (hover: hover) and (pointer: fine)` 内生效。

## Components

- **按钮**：默认是 macOS secondary push button——`--material-card` 底 +
  `--hairline-strong` 1px 边 + 正文墨字 + `--radius-control` 5px + `min-height: 26px`。
  主按钮 `--accent-fill` 实心 + `#ffffff` 字 + 无边框（**纯色，不用渐变**）。
  禁用主按钮改 `--accent-fill-disabled` / `--accent-fill-disabled-ink` 且
  `opacity: 1`——不给实心按钮加透明度（会变成浅色，白字既不可读又像还能点）。
  危险按钮 = `--tint-red-fg` 描边 + 同色文字 + 卡片底。
  链接按钮 = `--blue` 文字 + 无底无边框。
- **输入**：`--bg` 白底 + `--hairline-strong` 边 + `--radius-control`；
  聚焦时边框换 `--accent` + `3px` `--accent-focus-ring` 光晕；
  键盘聚焦另加 `2px solid var(--accent)` 轮廓（两套都要，不能互相压掉）。
  checkbox/radio 用 `accent-color: var(--accent)`，不继承 160px 最小宽度。
- **状态胶囊**：`--radius-chip` **4px**、`--type-body-size` 13px、`padding: 1px 8px`，
  tint 成对（见 §Colors Semantic）。`.chip` 默认走信息蓝组。
- **表格**：表头 **callout 12px / 600 / `--text-2` / 透明底 / 字距 0**——
  macOS 表头不铺色、与数据行同底；表头下沿的 `--hairline-strong` 是唯一的加重线。
  （`--type-micro-*` 11px 那一档仍在令牌里可引用，但表格表头用 callout。）数据行
  `--hairline` 分隔，hover 换 `--row-hover` 底色、不位移；数字列右对齐 + 等宽。
- **导航**：侧栏目录项 8px 12px、`--radius-control`；选中项 `--accent-selected` 实底 +
  `#ffffff` 字（旧世界的滑动指示器已删除，选中态只有一个元素承载）。
  顶栏是分段控件：未选中透明 + `--text-2`，选中同款胶囊。
- **卡片**：`--material-card` 实底 + `--hairline` 1px + `--radius-card` 10px +
  `--shadow-card` + `padding: 18px 20px`。统计卡数值走 largeTitle 26px **无衬线**，
  标签 13px，注脚 13px `--text-3`。
- **弹层 / 对话框**：`--material-raised` + `--material-blur` + `--shadow-pop` +
  `--radius-pop` 12px，遮罩 `--material-scrim`（浅 `.28` / 深 `.52`）。
- **顶部工具栏**：`--material` + blur，`min-height: var(--top-bar-h)`，
  下沿 1px `--hairline`，z-index 20。

### 圆角档位（参考库实测）

`--radius-button` 4（未指定尺寸的兜底）· `--radius-control` 5（regular）·
`--radius-control-large` 7（large / 多行输入）· mini/small 2 ·
`--radius-chip` 4（小签与按钮同档）· `--radius-card` 10 · `--radius-pop` 12 ·
`--radius-pill` 999。

## Dark Theme

深色是**窗口的深色外观**，不是把浅色值乘个系数：`--window-backdrop #161618`、
`--bg #1e1e1e`、`--bg-sunken #2a2a2c`、卡片 `#28282a`、面板 `#2c2c2e`；
文字 `#f5f5f7` / `#b0b0b6` / `#a0a0a6`；强调 `rgb(29,151,255)`，实心底压到
`#0070e8`（`#0A84FF` 上白字只有 3.65:1）、选中 `#1669e5`。

**The Dark Is Not Inverted Rule.** `@media (prefers-color-scheme: dark)` 里每个
颜色 / 材质 / 阴影令牌都**单独取值**，不复用浅色值。深色下阴影加重（`--shadow-card`
0.12 → 0.48），因为浅色阴影在黑底上不可见。判断一个深色改动是否合格，就看它有没有
出现在 dark 块里——只改了 `:root` 的改动在深色下等于没做。

## 降级三件套

三套媒体查询必须随每个动效 / 材质 / 边框特性一起交付，缺一即视为未完成。

1. **`prefers-reduced-motion: reduce`**：`animation / transition` 全关、`scroll-behavior: auto`；
   卡片 / 弹层 / 抽屉 / 手风琴 / 行悬停直接给终态（`opacity:1; transform:none`）；
   数值替换不做补间；按压 `scale` 取消。**只压时长是错的**——无限循环动画变快反而更难受。
2. **`prefers-reduced-transparency: reduce`**：`--material` → `--material-chrome`、
   `--material-raised` → `--material-card`、`--material-blur: none`，并逐个去掉
   `.topbar / .sidebar / .settings / .dialog` 的 `backdrop-filter`；
   事件条底纹换成按 fg 与页面底预混的不透明色（`--ev-N-bg` 有独立的浅/深两套预混值）。
   色值保持一致，只是不含 alpha——降级的变化是"实心"，不是"换色"。
3. **`prefers-contrast: more`**：`--text-2`、`--text-3` 合并进 `--text`，
   `--hairline` 提到 `--hairline-strong`（次级文字因此升到 8:1 以上）；
   卡片 / 弹层 / 时间线 / 顶栏的边框换 `--hairline-strong`。

## Accessibility & Inclusion

- **焦点（唯一事实来源）**：`:focus-visible` 是 macOS 式双环——
  `box-shadow: 0 0 0 2px var(--accent-focus-ring), 0 0 0 4px var(--accent)`：
  内圈 `2px` 高亮环（浅 `#6ea8ff` / 深 `#0a84ff`）、外圈 `4px` 实心强调色，
  `--radius-button` 跟随。表单控件另有一次 `2px solid var(--accent)` 轮廓，
  两套叠加而非互相覆盖——两者都丢掉或其中一个写 `outline: none`，都是回归。
- **对比度**：所有文字 **≥4.5:1**（含三级文字与状态胶囊内的 tint 文字）。
  禁用态改用弱墨 / 专用禁用色，不靠降低不透明度硬撑。
  焦点指示满足 WCAG 2.2 SC 2.4.11：不能为了好看写 `outline: none` 压掉实心环。
- **键盘**：弹层有焦点陷阱（打开时 `Tab` 与 `Shift+Tab` 在弹层内循环，关闭后焦点回到
  触发它的元素）、Esc 关闭、`skip-link` 直达主内容；
  折叠后的侧栏标签用 `.visually-hidden`（`clip-path: inset(50%)`）而不是
  `display:none`——后者会把文字从可访问名称里删掉，按钮变成无名按钮。
- **排版**：`font-kerning: normal`、关闭替换式连字；
  `::selection` 用 `--accent-tint` 底 + 正文色。

## 令牌映射（旧 → 新，节选）

`tokens.css` 末尾有完整表；这里是改动最容易被问到的几项。

| 旧 | 新 | 说明 |
|---|---|---|
| `--font-display`（衬线） | **删除** | h1 → `--type-large-title-*`、h2 → `--type-title3-*`、品牌 → `--type-title2-*` |
| `--accent` 陶土 `#d97757` | `--accent` 系统蓝 `rgb(0,88,224)` / 深 `rgb(29,151,255)` | 换身份，不是换色相 |
| `--accent-ink` / `--accent-solid` | `--blue` / `--accent-fill` | 正文链接档 / 实心按钮档 |
| （无） | `--accent-selected` / `--accent-selected-ink` | 新增；不透明选中填充 |
| （无） | `--accent-fill-pressed` | 新增；按下态 |
| `--type-page-*` 34px | `--type-large-title-*` 26px | |
| `--type-section-*` 19px | `--type-title3-*` 15px | |
| `--type-body-*` 14px | `--type-body-*` 13px | 加 `--type-body-weight` |
| `--type-aux-*` 13px | `--type-callout-*` 12px | 旧名保留为别名 |
| `--type-micro-*` 11px / +0.1em | 11px（footnote 档）/ **+0.06em** | 字距收窄避免中文表头折行 |
| `--type-stat-size` 40px 衬线 | `--type-large-title-size` 26px 无衬线 | |
| `--radius-card` 12 | 10 | |
| `--radius-control` 8 | 5 | 加 `--radius-button` 4 / `--radius-control-large` 7 |
| `--shadow-card`（近乎没有） | `0 1px 3px rgba(0,0,0,.12)` | 真阴影 |
| （无） | `--shadow-drawer` | 新增三级 |
| （无） | `--window-backdrop` / `--material` / `--material-raised` | 新增材质层 |
| `--brand-gradient` | **删除** | 零消费方，且渐变不属于 macOS 语言 |
| `--top-bar-h` 52px | 不变 | 硬约束 |
| `--track-h` / `--event-*` / `--ev-N` | 不变（名字与用途） | 只换色相 |

### 提示条的语气（banner）

`.banner` 是**中性**提示：凹陷纸底 + `--hairline` 描边 + `--text-2` 文字，
承载"说明 / 排序依据 / 最近处理"这类信息（当前 9 处在用）。

警告语气通过叠加 `.banner.warn` 获得（`--tint-orange-*`），只用于真正的异常：
切换确认、离开提醒、能力读取失败。

**看到什么就是错**：一个中性说明被画成橙色警告条，或 `.banner` 默认就是橙色——
后者会让整页充满"出事了"的错觉，而且让真警告失去分量。

## Do / Don't

**Do**
- 用"材质 / 不透明面 / 阴影档位"三件事建立层级；先说清一个元素属于哪一级。
- 让材质只出现在 chrome 上；内容卡片一律实底 + `--shadow-card`。
- 用系统蓝标记"当前"与"主操作"，覆盖率控制在 10% 以下。
- 在深色块里为每个令牌单独取色，阴影同步加重。
- 让读数（时间码、ID、版本、统计）等宽对齐、可逐字对账。
- 交付动效时同时交付三套降级媒体查询。

**Don't**
- 不要给内容卡片加 `backdrop-filter`，也不要在视频帧重绘区加模糊。
- 不要写渐变；不要用 `rgba` 做选中填充；不要把选中文字改成墨色。
- 不要新增第二强调色，也不要把蓝铺到整块背景或图标底色。
- 不要写衬线字体家族，不要恢复 `--font-display`。
- 不要为"好看"把正文缩到 13px 以下，或新增 1024 / 1280 断点。
- 不要复用浅色令牌值到深色，也不要用降低透明度代替禁用色。
- 不要用颜色作为唯一状态通道。

## 变更记录

- **2026-12-02（整体替换：纸面工作台 → 平台原生台）**：用户决定把视觉语言**整体替换**为
  macOS 平台原生，不是润色。旧世界「纸面工作台」（奶油纸底 `#faf9f5`、陶土强调
  `#d97757`、编辑衬线标题、平贴无投影、"No Glass" 禁令）**已废止**，本文档整份重写。
  三条硬禁令全部反转并写明原因：No Glass → 材质分层（限定内容卡片不透明）、
  One Accent 陶土 → 系统蓝、Flat Card → 真阴影三级（见 §世界替换说明）。
  数值来源 `3rdparty/macos_ui-dev` v2.2.3 实测；四项主动偏离参考库
  （对比度全部 ≥4.5:1、选中色改不透明、无壁纸改用 `--window-backdrop`、主按钮不用渐变）
  逐条登记在 §来源与主动偏离。
  范围：`web/src/styles/` 下 6 个页面样式文件（`shell / home / login / dialog /
  annotation` 与 `quality`、`training`、`users` 中的材质与色值引用）+ 令牌层
  `tokens.css` 全量重写（颜色 / 字阶 / 材质 / 阴影 / 圆角 / 控件尺寸 + 末尾新旧映射表）
  + 测试契约 `test_design_tokens.mjs`（`--top-bar-h` 52px、`--track-h` 34px、字阶、
  `--event-font` 引用 `--type-aux-size`、`--radius-card` 10 / `--radius-pop` 12 /
  `--radius-control` 5、三级阴影存在性）与 `test_batch5_styles.mjs` 的行悬停断言
  + 视觉基线 `test_fixtures/layout_baseline.json` 全量重录。（当时另有
  `test_fixtures/visual_pixels/` 的 32 张 PNG 像素基线，已于 2026-12-07 连同
  `smoke_visual_pixels.mjs` 一并移除，理由见 `docs/backend-regression-tests.md`。）
  保留项：信息架构、4px 间距基数、640/720/900 断点（+ 工作台 1180 例外）、动效预算、
  无障碍契约、`--track-h` / `--event-*` / `--ev-N` 事件几何。
- **旧世界归档：纸面工作台（已废止）** —— 2026-11-09 至 2026-12-02。要点留档：
  奶油纸底 `#faf9f5` + 纯白纸片；陶土 `#d97757` / `#a8492b` / `#b5522f` 三档，
  "陶土覆盖率 <10%"；Iowan Old Style / Palatino / Noto Serif CJK 衬线标题；
  九档字阶以外还有 34/19/40 三个展示档；卡片 1px 发丝线、无投影；
  全站禁 `backdrop-filter`（No Glass）；暖黑暗色 `#191817`。
  **不要从旧基线或旧实现里恢复这些值**——它们与新世界不兼容（尤其：陶土选中色、
  衬线 `--font-display`、平贴卡片）。
- **2026-11-10（品牌标记与登录页减法）**：品牌标记由渐变方块内的立方体改为**纯色机器人面徽**
  （`components/BrandMark.tsx`：宽额冠、内倾双眼、双颊通风口、中央立柱、下颌口槽；
  单色实心，几何为自绘，不复刻任何现成商标；侧栏与登录页共用）。本次替换保留该标记，
  底色改 `--brand-surface` 深墨实底。登录页删除说明段落与"数据格式/版本契约"规格表，
  只保留品牌、陈述句与表单。
- **2026-11-10（登录页版式）**：640px 居中卡片改为整屏两栏——左栏纸面陈述，右栏
  380px 登录纸；窄屏折成上下两段。本次替换改为 **macOS 登录窗**：整屏 `--material` 场景底 +
  380px 居中 `--material-raised` 窄卡 + `--shadow-pop`。同步重录 login 基线。
- **2026-11-09（视觉基线扩容）**：`smoke_visual_layout.mjs` 从 4 条页面扩到 18 条路由
  × 4 档宽度（72 状态）；传输、上传记录、转换表在窄屏改为 `.table-scroll` 内横滚并给最小宽度；
  长错误路径允许任意断行。该契约在本次替换中保持不变（仅基线图重录）。
