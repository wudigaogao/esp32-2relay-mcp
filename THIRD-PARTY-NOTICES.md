# 第三方组件与许可声明

本仓库（ESP32 2 路继电器 MCP 控制器）的原创代码以 MIT License 发布（见 [LICENSE](LICENSE)）。
以下第三方组件不在本仓库中再分发，仅作为依赖被引用；其版权归各自作者所有，使用时请遵守其各自许可。

---

## 1. xiaozhi-mcp

- 名称：xiaozhi-mcp（ESP32 小智平台 MCP 客户端库）
- 作者：toddpan
- 仓库：<https://github.com/toddpan/xiaozhi-esp32-mcp>
- 引用方式：本项目通过 `#include <WebSocketMCP.h>` 使用该库，**未在本仓库中复制或再分发其源代码**。
- 许可说明：该仓库自带的 `LICENSE.txt` 中包含版权声明与免责条款（文本为 BSD 三条款风格，并标注 "The Perl License, Version 3.0"）。由于该许可文件中的年份与版权人仍为占位符，具体条款请以作者仓库中的最新文件为准。
- 义务：如在你的衍生作品中再分发该库（源码或二进制），需保留其版权声明、许可条款与免责声明。

## 2. ArduinoJson

- 作者：Benoit Blanchon
- 许可：MIT License
- 仓库：<https://github.com/bblanchon/ArduinoJson>

## 3. arduinoWebSockets（WebSocketsClient）

- 作者：Markus Sattler（Links2004）
- 许可：LGPL-2.1
- 仓库：<https://github.com/Links2004/arduinoWebSockets>

## 4. ESP32 Arduino Core

- 维护：Espressif Systems
- 许可：LGPL-2.1（随 Espressif 的 Arduino-ESP32 核心发行）
- 仓库：<https://github.com/espressif/arduino-esp32>

---

## 商标与隶属关系

本项目为个人开源项目，与「小智」官方及其运营方无隶属、合作或背书关系。
「小智」及相关名称、标识归其权利人所有，本项目仅作兼容性说明之用。

## 免责声明

本项目按「现状」提供，不附带任何明示或暗示的担保。使用者应自行评估并承担使用风险，包括但不限于继电器驱动强电负载时的电气安全风险。
