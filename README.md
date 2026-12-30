# weread-app (`PseudoPower/weread-app`)

> 基于 [`libweread`](https://github.com/PseudoPower/libweread) 与 [`ibreader`](https://github.com/PseudoPower/ibreader) 的跨平台纯 C11 微信读书墨水屏客户端及插件库，面向 **ESP32-S31**、**ESP32-S3**、**树莓派（Linux E-Ink）** 与 **macOS / Linux 桌面**。

## 一套业务核心，三种交付形态（目标）

`weread-app` 同时依赖 `libweread` 和 `ibreader`，负责实现 `rd_source_weread`。三种交付形态共用一个 `weread_provider` 和同一套章节适配逻辑。职责划分与验收场景见[阅读集成设计](docs/reader-integration.md)。

1. **`weread-app` 独立客户端（树莓派 / Linux / 桌面）**：开机直达微信读书扫码与书架，界面中无任何插件配置心智负担；
2. **`libibr_weread` 动态插件（`.so` / `.dylib`）**：高阶用户可直接放入通用阅读器 `ibreader` 的 `plugins/` 目录，在同一阅读器内聚合本地书架与微信读书；
3. **ESP-IDF 静态组件（`ESP_PLATFORM`）**：供 [`eink-firmware`](https://github.com/PseudoPower/eink-firmware) 在 ESP32-S31（470）与 ESP32-S3（397）固件中静态挂载（函数表驻留 Flash XIP，未打开时零 RAM 占用）。

---

## 构建与测试（macOS / Linux / 树莓派）

```sh
git clone --recurse-submodules https://github.com/PseudoPower/weread-app.git
cd weread-app

cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```
