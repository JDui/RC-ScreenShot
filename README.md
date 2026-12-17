<div align="center">
  <img src="assets/rc-screenshot-logo.svg" width="98" height="98" alt="RC-ScreenShot">
  <h1>RC-ScreenShot</h1>
  <p>Windows 原生截图工具，支持单元选取、连续标注、连拍、滚动拼接和 Ultra HDR。</p>
  <p><a href="https://github.com/JDui/RC-ScreenShot/releases/latest/download/RC-ScreenShot.exe"><strong>下载 Windows x64 便携版</strong></a> · <a href="https://github.com/JDui/RC-ScreenShot/releases/tag/v0.7.11">v0.7.11 更新记录</a></p>
</div>

![在截图中用椭圆、箭头和文字标出热气球](assets/feature-editor.png)

适用于 Windows 10 1903 及以上版本。下载后直接运行 `RC-ScreenShot.exe`。升级时退出旧版并替换 EXE，保留同目录的 `RC-ScreenShot.config.json`。

## 开始截图

按 **`Ctrl+\`** 截图。拖动鼠标框选，按 `Ctrl+C` 复制或 `Ctrl+S` 保存。按 `Enter` 执行默认操作，`Esc` 逐级返回。

框选前按 **空格**，依次切换普通、窗口和单元模式。蓝色高亮表示当前模式。提示框会避开鼠标和连拍面板，优先显示在目标外，开始框选后自动隐藏。

![单元模式高亮时的空格切换提示与层级说明](assets/feature-mode-hint.png)

| 模式 | 怎么选 | 适合截取 |
| --- | --- | --- |
| 普通 | 拖出矩形，拖动边框或控制点微调 | 自定义区域 |
| 窗口 | 移到目标窗口，单击确认 | 整个应用窗口，按选区原尺寸截取 |
| 单元 | 指向控件，滚轮向上扩大一层、向下缩小一层 | 图片、按钮、卡片和表格单元格 |

### 单元选取

下图中，鼠标指向左上角的图片。蓝色亮框是当前选区，向上滚动一次选中含标题的卡片，再滚动一次选中图集窗口。也可以直接点击外层边框。

![单元模式下从图片到卡片再到图集窗口的三层选框](assets/feature-unit.png)

单元模式结合 Windows UI 自动化控件边界和截图中的局部边缘。识别完成后会自动更新鼠标下的目标，手动用滚轮选定的层级会优先保留。

| 输出方式 | 格式与透明度 |
| --- | --- |
| 复制 | 同时提供 PNG 和 CF_DIBV5，粘贴时的透明度取决于目标应用 |
| SDR 截图 | 区域和窗口截图默认都保存为 JPEG |
| HDR 截图 | 保存为带增益图的 Ultra HDR JPEG |

## 标注与调整

**拖动绘制，单击选中，单击空白取消选择。** 画完一个框，可以从它的边线上直接拖出第二个框。需要移动或缩放已有标注时，先单击同类标注，或按 `V` 进入选择工具。轻微手抖不会留下小点。

拖动选区的上边或左边时，标注固定在原图位置。暂时裁掉的部分在扩回选区后重新显示。拖动浮动栏左侧的六点手柄可以移动工具栏，切换工具时首行位置保持稳定。

**选择与调整 · `V`**　收起参数栏，直接拖动标注或控制点。在空白处拖动可平移选区。

![收起参数的选择工具栏](assets/feature-select-toolbar.png)

**滑条**　拖动滑块可快速调整，指向滑条滚动鼠标滚轮可逐格微调。数值每格变化 1 像素，百分比每格变化 1 个百分点。滑条端点用图形表示效果，右侧显示当前数值。

**辅助绘制**　按住 `Shift`、`Ctrl`、`Alt` 中任意一个键即可启用。画笔沿附近的图像边缘绘制，矩形和椭圆锁定为正方形和正圆，直线与箭头按 15° 吸附。可以在拖动中按下或松开，松开最后一个修饰键即可恢复自由绘制。

**图形 · `R` 矩形 / `E` 椭圆**　空心色样控制描边，实心色样控制填充。点带斜杠的圆圈可关闭或恢复填充。矩形左下方的滑条调整圆角半径，最大圆角自动限制为短边的一半。

![矩形工具的线宽、圆角半径、描边色、填充色和不透明度](assets/feature-annotation-toolbar.png)

**直线 · `L`**　第一行依次调整线宽、虚线密度和不透明度。密度越靠左，虚线间隔越大，滑到最右端即为实线。下方显示线型预览。单击已画好的直线可以重新调整。

![直线工具的虚线密度与线型预览](assets/feature-line-toolbar.png)

**箭头 · `A`**　第一行依次调整线宽、曲率和不透明度。第二行的胶囊按钮从左到右分别为实心直箭头、开口直箭头、虚线空心箭头、开口曲线箭头和虚线曲线箭头。每支曲线箭头在起笔时随机生成贝塞尔曲线。选中后可以调整曲率、样式或拖动两个端点，曲线的弯曲方向保持不变。

![五种箭头及曲率滑条](assets/feature-arrow-toolbar.png)

**文字 · `T`**　第一行依次调整字号、描边宽度和不透明度。第二行切换横竖排、描边和文字颜色。字号范围为 8–256 像素，前 65% 的滑轨用于 8–48 像素。标注优先使用 MiSans，未安装时使用微软雅黑 UI。描边根据文字颜色自动选择深色或白色。

![文字工具的三条等长滑轨和下方的方向、描边开关及色板](assets/feature-text-toolbar.png)

单击输入，`Enter` 换行，`Ctrl+Enter` 确认，`Esc` 取消。双击已提交的文字可以继续编辑。

**画笔 · `P`**　按住任一绘制修饰键时，画笔会寻找指针附近的清晰边缘。离开边缘后，笔迹继续跟随指针。第一行依次调整线宽、防抖和不透明度。防抖滑条可在 0–100% 之间调整，下方的笔迹随之变化。单击已有笔画可重新调节，降到 0% 可恢复原始轨迹。

![画笔的线宽、不透明度与防抖预览](assets/feature-pen-toolbar.png)

**马赛克 · `M` 画笔 / `Shift+M` 框选**　中间切换像素化、模糊和覆盖。使用像素化或模糊时，左侧调整笔径或矩形边缘羽化，右侧调整强度。

![马赛克画笔的笔径、处理方式与强度](assets/feature-mosaic-toolbar.png)

**针对 AI 大模型尝试还原马赛克的场景，程序会先用随机噪波扰动原始像素，再执行像素化或模糊。** 这项处理旨在干扰模型根据色块均值和局部细节推断原图，无法保证内容不可辨认。

**遮挡敏感信息时请选「覆盖」**。矩形直接填充不透明纯黑，画笔内部保持不透明纯黑，仅在轮廓外沿做抗锯齿处理。请让纯黑区域完整盖住敏感内容。

![矩形覆盖模式使用纯黑色且不透明](assets/feature-cover-toolbar.png)

## 连拍与长截图

### 连拍

按 **`Alt+\`** 连拍，默认每 0.08 秒拍一张，共 6 张。点击叠片按钮展开缩略图，悬停预览，单击选定。拍摄张数支持 2–30 张，间隔支持 0.05–0.99 秒。

![从五帧热气球画面中挑选一帧](assets/feature-burst.png)

### 滚动长截图

单张截图框选后，点击复制按钮左侧的长截图图标，选择向上、向右或向下滚动。应用向选区中央所在的窗口发送滚轮事件，逐帧对齐拼接。按 `Enter` 结束采集，在预览中裁剪、标注或输出。

![长截图的向上、向右和向下滚动按钮](assets/feature-scroll.png)

以上界面使用示例风景图离屏渲染，图集用于演示选区层级和窗口导出效果。

## 快捷键与命令行

| 快捷键 | 操作 |
| --- | --- |
| `[` / `]` | 减小 / 增大尺寸 |
| `C` / `O` | 选择颜色 / 循环不透明度 |
| `Ctrl+Z` / `Ctrl+Y` | 撤销 / 重做 |
| `Delete` / `Backspace` | 删除选中的标注 |
| `Ctrl+C` / `Ctrl+S` | 复制 / 保存 |
| `Enter` / `Esc` | 确认 / 返回 |

截图与连拍快捷键支持反引号（<kbd>`</kbd>）、反斜杠、方括号和常用标点。单独绑定符号键后，打字也会触发截图，建议配合 Ctrl 或 Alt 使用。

命令行支持 `--silent`、`--capture` 和 `--settings`。

## 已知平台限制

- 不捕获安全桌面，也不绕过 DRM 或受保护内容。
- 窗口模式裁剪冻结桌面画面；窗口被遮挡的部分不会被重新抓取。
- 普通 SDR 单次截图优先一次读取整个桌面。画面为空或显示器布局变化时，自动改用 DXGI。HDR 和混合屏幕保留 DXGI 捕获，避免丢失亮度信息。
- 当前版本不包含 OCR、云上传、截图历史和 ARM64。
- 长截图依赖窗口响应滚轮事件：不响应 `WM_MOUSEWHEEL` 的应用（部分游戏和自绘画布）无法自动滚动拼接。

## 图标素材

[应用 Logo 的 SVG 源文件](assets/rc-screenshot-logo.svg)采用取景框与指针图形。[Windows 图标](assets/rc-screenshot.ico)包含 16–256 像素的 11 个尺寸，供程序、托盘和窗口使用。

[图标设计稿](assets/toolbar-icons-source.png)使用内置 imagegen 生成（[提示词](assets/toolbar-icons-prompt.txt)）。`assets/*-icon.svg` 提供可编辑的矢量稿，程序在 `src/overlay.cpp` 中用 Direct2D 按 24 单位网格绘制。

## 开发构建

需要 Visual Studio 2022（Desktop development with C++）、Windows 10/11 SDK 和 CMake 3.24+。

完整构建、测试并安装 Release 版本：

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Preset windows-release -Test -Install
```

快速开发构建可暂时关闭 HDR JPEG 编码器：

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Preset windows-fast -Test
```

## 第三方组件

Ultra HDR 编码使用 Google/AOSP `libultrahdr`，固定使用 commit `b2aacb366e1542cfc29605cb0d8a0ebd06bb07f8`，遵循 Apache-2.0 或 MIT 双许可证。构建时静态链接 JPEG 依赖，并写入 Ultra HDR XMP 与 ISO 21496-1 元数据。Windows 平台 API 和编解码器由系统提供。
