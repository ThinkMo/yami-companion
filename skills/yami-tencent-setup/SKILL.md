---
name: yami-tencent-setup
description: Guide new Yami users inside WorkBuddy to activate Tencent Cloud's free trial quotas (1M free Hunyuan LLM/Vision tokens + monthly free ASR + free TTS characters), create API keys, configure `.env`, verify connectivity, and launch the local Yami backend.
---

# 芽米 × 腾讯云免费额度一键配置指南（WorkBuddy Skill）

当用户说「帮我配置芽米模型和语音」「开通腾讯云免费额度」「配置混元和 ASR」「部署本地芽米后端」时，按本 Skill 的步骤一步步引导用户完成配置。**全程使用腾讯云新用户免费试用额度，无需购买其他商业大模型 Key。**

---

## 一、腾讯云免费试用额度说明（告知用户）

一个腾讯云实名账号即可同时白嫖芽米所需的全部 3 项云端 AI 能力：
1. **腾讯混元大模型（LLM 对话 + Vision 拍题/识图）**：新用户首次开通通常赠送 **100 万 Token 免费资源包**（OpenAI 兼容接口 `https://api.hunyuan.cloud.tencent.com/v1`，支持 `hunyuan-turbos-latest` 与 `hunyuan-turbos-vision`）。
2. **腾讯云语音识别（ASR，听懂孩子说话）**：开通后通常享有每月 **5,000 次一句话识别 / 5 小时实时语音识别** 常驻免费额度。
3. **腾讯云语音合成（TTS，桌宠播报人声）**：新用户可在控制台领取 **免费字符资源包**（若未领取，芽米也会自动降级到本机免费语音 `macOS say` / `edge-tts` / `Windows SAPI`）。

---

## 二、分步引导流程（WorkBuddy 逐项引导，等用户提供 Key 后自动写入 `.env`）

### 第 1 步：获取混元大模型 API Key（LLM + 视觉拍题）
请用户打开并完成：
1. 登录腾讯云控制台并完成实名认证：<https://console.cloud.tencent.com/hunyuan>
2. 开通「混元大模型 / TokenHub」服务（确认已自动领取新用户百万 Token 免费资源包）；
3. 进入「API 密钥 / OpenAI 兼容接口」页面，点击创建 **API Key** 并复制发给 WorkBuddy。

### 第 2 步：开通 ASR / TTS 并获取 `SecretId` & `SecretKey`
请用户打开并完成：
1. 语音识别控制台开通免费服务：<https://console.cloud.tencent.com/asr>
2. （可选）语音合成控制台领取免费字符包：<https://console.cloud.tencent.com/tts>
3. 进入访问管理 API 密钥页面：<https://console.cloud.tencent.com/cam/capi>
4. 点击「新建密钥」，复制 **`SecretId`** 和 **`SecretKey`** 发给 WorkBuddy（注意 `SecretKey` 仅显示一次）。

### 第 3 步：WorkBuddy 自动写入 `.env`（绝不提交到 Git）
收到用户提供的 3 个凭证后，检查仓库根目录 `.env`（若不存在先从 `.env.example` 复制），写入或更新以下键：

```dotenv
YAMI_BACKEND_PROFILE=workbuddy
YAMI_AGENT_PROVIDER=tencent_hunyuan

# 腾讯云混元（百万免费 Token：对话 + 视觉拍题/黑板照）
YAMI_HUNYUAN_API_KEY=<用户提供的混元 API Key>
YAMI_HUNYUAN_BASE_URL=https://api.hunyuan.cloud.tencent.com/v1
YAMI_HUNYUAN_MODEL=hunyuan-turbos-latest
YAMI_HUNYUAN_VISION_MODEL=hunyuan-turbos-vision

# 腾讯云 ASR / TTS（每月免费语音识别 + 语音合成）
YAMI_TENCENT_SECRET_ID=<用户提供的 SecretId>
YAMI_TENCENT_SECRET_KEY=<用户提供的 SecretKey>
YAMI_TENCENT_TTS_VOICE_TYPE=101001
```

### 第 4 步：运行连通性自检与启动服务
写入 `.env` 后，由 WorkBuddy 在项目根目录执行两步验证：

1. **验证混元 LLM 与能力清单**：
```bash
.venv/bin/python -c "from backend.providers import get_capabilities, get_llm_provider; print(get_capabilities()); text, prov = get_llm_provider().chat_completion([{'role':'user','content':'用10个字跟四年级小学生打个招呼'}], max_tokens=64); print('OK:', prov, text)"
```
2. **启动本地芽米服务并生成 `.workbuddy/mcp.json`**：
```bash
python yami.py workbuddy
```
3. 提醒用户：
   - 浏览器打开 `http://127.0.0.1:8000/guardian` 即可使用家长端；
   - 未来如果不想在家里常开电脑、想切换到官方云端 SaaS 时，直接点家长端「设置 → 导出家庭迁移包（JSON）」即可把孩子档案、宠物小屋、作业与成长记录一键无损迁移过去。
