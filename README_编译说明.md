# Paperclip 编译与使用说明

## 依赖
- Windows + MinGW-w64 g++（或其他 Windows 环境的 g++）
- libcurl（MinGW 通常自带，或从 https://curl.se/windows/ 下载开发包）

## 编译
```bash
g++ -O2 -std=c++17 paperclip.cpp -o paperclip.exe -lcurl -lgdi32
```

## 目录结构（按你的设计）
```
Paperclip/
├─ paperclip.exe
├─ Plugin/        # 预留：插件
├─ Project/       # 预留：工具库 (json.h / libcurl / sqlite3 / Tools)
├─ Public/
│  └─ config.txt  # API 配置（必须）
└─ UserData/      # 自动生成：日志、build 记录
```

## Public/config.txt 格式
每行一个模型：`vision <base_url> <api_key> <model_id>`

示例（Kimi 视觉模型）：
```
vision https://api.moonshot.cn/v1 sk-xxxxxxxx moonshot-v1-8k-vision-preview
```

任何 OpenAI 兼容端点都可以用（Kimi / DeepSeek / Qwen-VL / GPT / Claude 转发），
只要 model 支持图片输入即可。

## 运行
```bash
paperclip.exe "打开记事本，输入 Hello Paperclip，然后保存到桌面"
```
或不带参数运行，交互输入目标。

## 工作方式
1. Agent 先 `<see/>` 截图（缩放到 1280 宽，内置零依赖 PNG 编码）
2. 截图以 base64 发给多模态模型（OpenAI 兼容 image_url 格式）
3. 模型输出标签，程序用 SendInput 真实执行鼠标/键盘
4. 循环直到模型输出 DONE 或达到最大步数（默认 60）
5. `<build>` 标签会在后台线程启动子 Agent（共享同一屏幕，所以目前
   建议一次只跑一个 GUI Agent；真正的隔离需要虚拟机/多桌面）

## 已知边界 / 后续方向
- 对话历史是简易截断版（8000 字符），后续可换 json.h 做正式消息数组
- 子 Agent 与主 Agent 共享屏幕会抢鼠标 —— 生产方案：子 Agent 用
  Windows 虚拟桌面 API 或 RDP 会话隔离
- 截图坐标换算：模型看到的图是 1280 宽缩放图，系统提示词里已要求它
  换算回真实分辨率；若点击偏移明显，把 shotW 改成屏幕实际宽度即可 1:1
- 安全提醒：这是完全的电脑控制权，请先在虚拟机里测试
