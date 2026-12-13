# 芽米学习伙伴（Yami Learning Companion）

[English](./README.md) | **简体中文**

> **软硬一体开源小学生 AI 学习陪伴伙伴**：打通 **学校钉钉通知/作业 → 家长端 Web 统筹 → ESP-Mosaico S31 桌宠全双工语音陪伴与 480×480 宠物小屋激励**。

---

## 核心特性

- **家长端 Web（晨光白瓷三栏工作台 · 离线秒开 · 手机竖屏适配）**：
  - `今日`（课表与明日书包优先提醒 / 今日作业 / 今日待办 / 复习与预习 / 教师今日反馈 / 历史日历回看）；
  - `成长`（月度成长日历 / 教师表扬与课堂表现看板 / 真实国家教材单元进度与单元卷掌握追踪 / 习惯养成自动统计 / 情绪晴雨表 / 按天语音对话与长期记忆遗忘）；
  - `技能`（按孩子独立启停 5 大 AI Skill + 快捷听写与错词自查）；
  - `设置`（多孩档案 / 每周课表录入 / 定时任务双通道提醒 / Mosaico 配对 / 钉钉集成 / 芽米宠物小屋 / 后端模式与家庭迁移包导出导入）。
- **统一接入层（跨渠道去重 + 老师改题 + 死信保护）**：
  - 支持本机 `dws` CLI 自动轮询、钉钉 Stream 长连接机器人（免公网域名）、WorkBuddy MCP（12 工具）与 Web 手动录入；
  - 统一按「同家庭本地学习日 + 同学生 + 同科目」语义去重（`P42` = `第42页`），隔天例行作业不误杀；支持老师更正作业自动升级版本并取消过期提醒；轮询 3 次失败自动死信保护防烧 Token。
- **双后端抽象 + WorkBuddy 腾讯云免费试用 + 双向无损迁移**：
  - 支持 **WorkBuddy 本地模式**（内置引导 Skill 帮新用户一键开通腾讯云混元 **100 万免费 Token** + 每月免费 ASR + 免费 TTS）与 **云端 SaaS 托管模式**（免家里开电脑）；
  - 支持本地 ⇄ SaaS 家庭核心资产（孩子档案、宠物小屋、作业与历史日历、表扬、记忆）标准 JSON 包无损双向迁移。
- **统一拍照基础 Tool + 定时任务双通道提醒**：
  - `capture_device_photo` 统一支撑：孩子语音说“帮我看下这道题”直接拍题（防剧透苏格拉底启发）、作业拍照留证、家长钉钉单聊问学习状态直接回发**真实书桌照片**、WorkBuddy MCP 直接调用桌宠抓拍；
  - 支持接送放学、收拾书包等固定时间提醒，同时触发**钉钉家庭群通知 + Mosaico 语音播报**；
  - 支持家长在钉钉拍**单元测验卷照片**，自动识别学科、单元、分数与错题薄弱点，更新教材掌握进度并将薄弱点加入次日巩固。
- **ESP-Mosaico S31 桌面硬件伴学**：
  - 480×480 AMOLED《芽米宠物小屋》9 只逐帧动态萌宠、学习任务赚宠粮币、7 天未照顾离家出走与 100 币温情召回；
  - 6 位配对码 + NVS 持久化（令牌与 `backend_url` 统一存储），支持 WS 流式语音与柔和快门音按需 V4L2 抓拍。

---

## 系统架构

```mermaid
flowchart LR
    DT["钉钉生态<br/>dws 自动拉取 / Stream 机器人 / Webhook"] --> API["FastAPI Gateway<br/>(无状态 API + 多租户 JWT)"]
    API --> AGENT["Agent Harness<br/>Doubao Seed 2.1 多模态 + DeepSeek"]
    API <--> DB["SQLite (开发) / PostgreSQL 16 (生产)"]
    WORKER["yami-worker<br/>提醒调度 & Graphiti Outbox"] <--> DB
    WORKER <--> NEO4J["Neo4j 5 + Graphiti<br/>长期学习记忆图谱"]
    WEB["家长端 Web<br/>/guardian"] <--> API
    HW["ESP-Mosaico S31<br/>480x480 宠物小屋 + 全双工语音"] <-->|WS /v1/ws/voice| API
```

---

## 快速开始（Windows / Linux / macOS 极简零 Docker 启动）

### 方式 A：直接发 Git 仓库链接极简体验（AI Agent / 本地一行）

- **最简单（零命令，直接丢 Git 链接给 AI）**：把本仓库 GitHub 链接发给 **Antigravity / Codex / WorkBuddy / Claude Code / Cursor**，说一句 **「帮我拉取这个仓库并在本地启动演示」**——AI 会自动读取根目录 [AGENTS.md](./AGENTS.md)，在 **Windows / Linux / macOS** 全自动完成克隆、装依赖与启动（零 Docker、零 Bash）。
- **本地终端一行命令（Windows / Linux / macOS，仅需 Python 3.9+）**：

```bash
git clone https://github.com/ThinkMo/yami-companion.git && cd yami-companion && python yami.py demo
```

> 1 分钟内启动并在浏览器打开 **http://127.0.0.1:8000/guardian**。
> **WorkBuddy + 腾讯云免费试用（推荐新用户）**：在 WorkBuddy 中打开本仓库并说「帮我按 `skills/yami-tencent-setup/SKILL.md` 配置腾讯云免费额度并启动芽米」，即可引导领取混元百万免费 Token + 免费 ASR/TTS，并自动执行 `python yami.py workbuddy` 挂载 12 个 MCP 工具。

WorkBuddy 在多孩子家庭录入或查看档案前，先用 `yami_list_students` 查名册，再传入选中的 `student_id`。设备抓拍需要更新到支持 `camera_request_id` 的 S31 固件，并将设备切换到目标孩子。家长端撤回该孩子的摄像头授权时，会清除同一安装目录下 `.yami_run/camera_previews/` 中该孩子的新抓拍预览。Worker 定期清理超过 7 天的预览。早期版本保存在 `.yami_run/camera_tmp/` 的文件没有孩子归属信息，请在确认用途后按需手动清理。
> **本地 ⇄ 云端 SaaS 数据迁移**：`python yami.py export -o yami-family.json` / `python yami.py import yami-family.json`（也可在家长端「设置」一键导出/导入）。

### 方式 B：完整版（Docker PostgreSQL 16 + Neo4j 5，macOS / Linux）

```bash
./scripts/setup.sh --docker
./scripts/yami_up.sh start   # 后台守护启动 API、Worker、钉钉 Stream、dws 轮询
./scripts/yami_up.sh status
```

---

## 钉钉接入指南（免公网域名）

1. **Stream 模式机器人（家长单聊与班群导入）**：
   - 在钉钉开放平台创建企业内部应用并开启「机器人」能力，**消息接收模式选择 Stream 模式**；
   - 将 `ClientId (AppKey)`、`ClientSecret` 填入家长端 **设置 → 钉钉集成配置**（或 `.env`）。在 `.env` 中设置 `YAMI_FAMILY_ID` 和可通过单聊发送指令的 `YAMI_DINGTALK_GUARDIAN_IDS`，再重启 Stream 服务。
2. **家庭私群 Webhook 提醒**：
   - 在家庭小群（勿在学校群）添加「自定义 Webhook 机器人」，安全关键词填 `芽米`，复制 Webhook URL 填入家长端「设置」并点击「测试提醒」。
3. **免转发自动拉取学校工作通知（`dws` CLI）**：
   - 安装官方 [dingtalk-workspace-cli](https://github.com/DingTalk-Real-AI/dingtalk-workspace-cli) 并执行 `dws auth login`；
   - 在 **设置 → 钉钉集成配置 → 班群与任课老师** 中逐个填写班群的 `openConversationId`，选择孩子，并填写任课老师的钉钉发送者 ID 和科目。服务端的 `YAMI_FAMILY_ID` 对应本机 DWS 登录账号所属的芽米家庭。保存后点击 **立即同步钉钉**，后台轮询也会每两分钟同步一次。

---

## ESP-Mosaico S31 本地编译与烧录指南

### 前置条件
- 硬件：ESP-Mosaico S31 开发板 + USB-C 数据线
- 工具链：安装支持 ESP32-S31 的 ESP-IDF 6.2+，构建前激活其环境。
- 确保电脑与 Mosaico 连接在**同一局域网 Wi-Fi**

脚本使用仓库中的 `firmware/yami` 源码和固定版本的 ESP-Mosaico SDK，构建应用及配套 UI 包。首次构建需访问 GitHub 和 Espressif 组件仓库。已有同版本 SDK 时，可用 `YAMI_MOSAICO_VIBE_DIR` 指定其目录。

已有桌宠需要更新应用和 UI 包，才能使用待办翻页和番茄钟到点后的确认流程。

### 一键编译并烧录

```bash
# 自动识别本机局域网 IP 与 USB 串口，编译并烧录到 ESP-Mosaico
./scripts/flash_mosaico.sh

# 如需手动指定后端地址、串口或烧录后查看串口日志：
./scripts/flash_mosaico.sh --backend http://192.168.1.100:8000 --port /dev/cu.usbmodem1101 --monitor

# 仅验证编译（未插板子）：
./scripts/flash_mosaico.sh --build-only
```

### 设备首次配对
1. 烧录完成后给 Mosaico 上电，屏幕将展示 **6 位数字配对码**；
2. 打开家长端 Web → 右上角 **「家长账号」** 登录/注册 → 进入 **设置 → Mosaico 设备绑定** 输入 6 位配对码即可完成绑定；
3. 绑定令牌自动保存在设备 NVS 分区，断电重启免重配。

---

## 开源发布前安全检查

发布到 GitHub 等公开仓库前，请确认以下本地文件已被 `.gitignore` 忽略且未进入提交历史：
- `.env`（包含 LLM / 腾讯云 / 钉钉密钥）
- `yami_dev.db`（本地家庭数据库）
- `.dws_synced_ids.json`（本地钉钉同步游标）
- `.yami_run/`（本地运行日志与 PID）

---

## 设计与架构文档

- [系统架构设计 (中文)](./docs/ARCHITECTURE_CN.md) · [System Architecture (EN)](./docs/ARCHITECTURE.md)
- [UI 与交互设计规范 (中文)](./docs/UI_UX_CN.md) · [UI & UX Design System (EN)](./docs/UI_UX.md)

---

## License

[MIT License](./LICENSE)
