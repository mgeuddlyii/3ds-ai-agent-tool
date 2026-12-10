#!/usr/bin/env python
# -*- coding: utf-8 -*-
"""manual_texts.py —— 说明书正文（中/繁/英三套语言槽）

3DS 的 HOME 菜单按**系统语言**挑语言槽：用户是中文系统就读 CHN_zh，
英文系统读 USA_en，港台繁体读 TWN_zh。所以三套都要有，
否则切语言之后说明书又变回日文（或者干脆空白）。

为什么 CHN_zh 和 TWN_zh 内容一样：我们只有简体稿。
繁体用户读简体是能读的（比空白好），以后有繁体稿再替换这一个键即可。

⚠️ 每句的**字符数**必须能塞进对应的文本槽：
   样本里常见的槽是 20~30 字符，最窄的只有 9，最长的 135。
   英文一个字母占一个槽位，所以英文短句比中文更紧 ——
   写超了会被 fill_cn 截断（不会撑破结构，但会少几个字母）。
"""

# 页号 → 句子列表（按顺序填进各页的文本槽）
LANGS = {
    "CHN_zh": {
        "index": [
            "目录",
            "这是什么",
            "安装与卸载",
            "配置 API Key",
            "对话与输入",
            "动作与安全",
            "常见问题",
        ],
        "pages": {
            0: [
                "3DS AI Agent Tool",
                "掌机上的 AI 助手",
                "把大模型的对话搬上 3DS",
                "支持 DeepSeek 智谱 Kimi 通义",
                "断网也能用内置剧本演示",
                "每个动作都要你按 A 确认",
            ],
            1: [
                "安装 把 3dsx 放进 SD 卡 3ds 目录",
                "用 Homebrew Launcher 启动",
                "或者把 cia 装到主菜单",
                "cia 用 FBI 安装 需要签名补丁",
                "配置和密钥都在 3ds aiconsole 里",
                "卸载 删掉该文件夹和图标即可",
            ],
            2: [
                "先选服务商 再填自己的 API Key",
                "Key 加密保存在 SD 卡上",
                "不会上传到任何地方",
                "没有 Key 也能进入离线演示",
                "先看清界面是怎么运作的",
                "换服务商不影响已有对话",
            ],
            3: [
                "下屏输入框按 A 打字",
                "拼音候选按 A 上屏 Y 发送",
                "按住 ZL 可以直接语音输入",
                "回复里的表格和代码单独排版",
                "长回复推摇杆滚动",
                "X 打开操作菜单",
            ],
            4: [
                "模型只能请求白名单里的动作",
                "每条都要你在确认屏按 A",
                "路径由程序解析 模型给不了",
                "安全等级 L1 到 L5",
                "决定它能请求什么",
                "模型自己不能提权",
            ],
            5: [
                "发不出去 先看状态行的 HTTP 代码",
                "忘记密码 删掉 config.json 重来",
                "换模型 在设置里改",
                "或在下屏第 0 格左右切换",
                "长按 HOME 图标看说明书",
                "问题反馈请附上 status.txt",
            ],
        },
    },

    "USA_en": {
        "index": [
            "Contents",
            "What it is",
            "Install",
            "API key",
            "Chat",
            "Actions",
            "FAQ",
        ],
        "pages": {
            0: [
                "3DS AI Agent Tool",
                "An AI agent on 3DS",
                "Chat with big models",
                "DeepSeek Zhipu Kimi Qwen",
                "Offline demo works too",
                "Every action needs your A",
            ],
            1: [
                "Install: 3dsx to /3ds/",
                "Launch from Homebrew Menu",
                "or install the cia",
                "FBI needs sigpatches",
                "Config in 3ds/aiconsole",
                "Uninstall: delete folder",
            ],
            2: [
                "Pick provider, add key",
                "Key encrypted on SD card",
                "never uploaded anywhere",
                "No key? Use offline demo",
                "to see how the UI works",
                "Switch keeps your history",
            ],
            3: [
                "Type with A on keyboard",
                "A picks, Y sends",
                "Hold ZL to speak",
                "Tables and code laid out",
                "Push stick to scroll",
                "X opens action menu",
            ],
            4: [
                "Model can only ask",
                "Every request waits for A",
                "App resolves the path",
                "Security levels L1 to L5",
                "decide what it may ask",
                "It cannot raise its level",
            ],
            5: [
                "Send fails? Check HTTP code",
                "Forgot password? Del config",
                "Change model in settings",
                "or on the first row",
                "Long-press HOME for manual",
                "Bugs: attach status.txt",
            ],
        },
    },
}

# 繁体沿用简体稿（只有简体是人工写的）。以后有繁体稿，改这里即可。
LANGS["TWN_zh"] = LANGS["CHN_zh"]

# 语言槽名 → 这个槽在 HOME 菜单下对应哪些系统语言（只用于日志说明）
LANG_NAMES = {
    "CHN_zh": "简体中文",
    "TWN_zh": "繁体中文（沿用简体稿）",
    "USA_en": "English",
}
