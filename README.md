# DeskTidy

<img src="assets/app_icon_source.png" width="96" align="right" alt="DeskTidy 图标">

**把杂乱的 Windows 桌面，整理成有分区的桌面。**

DeskTidy 是一个 Windows 桌面整理工具：用半透明分区框把图标分组归置，配合多页桌面、布局快照和自动整理规则，让桌面长期保持有序；同时内置桌面宠物、DeskNote 便签、账号库与两步验证器、截图/录屏等日常小工具，一个程序管好桌面上的事。

<!-- 发版改版本：跑 scripts/bump_version.py 自动同步本徽章/文末、docs 两介绍页与根 VERSION，勿手改 -->
![Version](https://img.shields.io/badge/version-5.0.9-blue) ![Platform](https://img.shields.io/badge/platform-Windows-lightgrey)

公开仓库与安装包：[github.com/Bowen-Yu0926/DeskTidy](https://github.com/Bowen-Yu0926/DeskTidy) · [Releases](https://github.com/Bowen-Yu0926/DeskTidy/releases)

> 本分支以 **`native/` Win32 实现** 为准。原 Python / PyQt 应用代码已移除。

## 适合谁

- 桌面图标常年铺满、找文件靠肉眼扫描的人
- 想按项目/用途分区放图标，又不想手动维护的人
- 希望桌面好看一点：成套主题、桌面宠物都可换
- 需要顺手的便签、截图、SSH 终端和账号/验证码管理，又不想装一堆小软件的人

## 核心功能

### 桌面分区与分页

- **分区（Fences）**：把图标拖进半透明分区框分组管理，可移动、缩放、折叠；拖拽框选可直接圈出一个新分区
- **成套主题**：云白、曜石、青瓷、暮金、深海、琉璃共 6 套，另有「跟随壁纸」自适应；每套有专属材质与饰品（玻璃云朵 / 菱形宝石 / 青玉如意 / 金怀表 / 贝壳 / 棱镜水滴），透明度与色差逐套设计，选一套即联动分区、灵动岛、宠物气泡簇与气泡；分区带柔和投影，标题页签可合并切换
- **分页**：多页桌面分别摆放分区，宠物气泡簇或灵动岛二选一切换，页面可重命名
- **钉选与规则**：图标钉选固定位置；整理规则按文件类型、文件名模式匹配，一键整理时把图标钉进指定分区
- **文件夹门户**：分区可镜像任意文件夹的内容，文件夹里增减文件即时反映
- **布局快照**：一键保存/恢复整套桌面布局，应用前可预览；另有可视化布局编辑器
- **多显示器**：分区几何严格限制在所在显示器的工作区内，支持按显示器的布局档案与显示变更后的布局自愈
- **Peek**：快捷键把桌面分区临时提到所有窗口之上，用完即走

### 桌面宠物

- 七个 3D 玩具风角色：贝贝、小美、剑仙、蕉蕉、墨墨、老哲、布里茨，逐帧动画、无感知延迟
- 五种互动：点击摸头、拖拽移动、松手抛掷下落、把文件拖到宠物身上删除（送回收站）、各自的等待动画（趴着打游戏 / 捉蝴蝶 / 树下小憩等）
- 右键菜单：待机、专属等待、关闭；角色在设置里切换，说话气泡、粒子效果齐全

### DeskNote 便签

- 与 DeskTidy 同装的便签程序：多标签编辑、源码视图与所见即所得排版、文档大纲、专注与打字机模式
- 笔记库文件树可折叠、行尾图标关闭/删除，多文件管理与全文搜索、查找替换、Markdown 预览与导出

### 效率工具箱（扩展功能，可按需开关）

- **区域截图**：框选截图、点击窗口截图，选区旁工具条就地标注，截完可贴图钉在桌面
- **桌面录屏**：基于 ffmpeg，支持暂停/继续、画质与麦克风选择
- **文件搜索**：全盘快速搜索，键盘流操作（↑↓ 选择、Enter 打开），也可定位到文件夹
- **SSH 终端**：独立进程，多页签连接、跳板与端口转发、scp 上传下载，主机列表本地加密
- **其他**：计算器、灵动岛、常用文件夹与公共区域

### 安全与账号

- **云端账号库**：登录后多端同步；支持零知识加密（PBKDF2 + AES-GCM），服务端只存密文
- **本地保险库**：DPAPI 加密存储，支持导出/导入、密码生成、复制后自动清空剪贴板
- **TOTP 验证器**：两步验证码管理，支持二维码图片导入与 Google Authenticator 迁移格式导入，也可把全部账号导出为二维码图片备份/迁移（后续新增账号一并导出；导出图等同密钥，请妥善保管）；面板可锁定/解锁，不登录的本机模式可离线看码

### 通用

- 全局热键（整理、显隐图标、Peek、翻页、截图、录屏、搜索、便签等）均可在设置 → 快捷键改绑
- 中英双语界面、开机自启、单实例、通过 GitHub Releases 检查更新

## 快速开始

1. 打开 [Releases](https://github.com/Bowen-Yu0926/DeskTidy/releases) 下载最新安装包
2. 运行安装包完成安装，启动 DeskTidy
3. 首次运行有分步引导；在桌面上拖拽框选即可创建第一个分区，把图标拖进去

系统要求：Windows 10 1809+ / 11 x64。VC++ 运行时已静态链接、无需另装；设置/帮助/DeskNote 编辑/SSH 终端需要 WebView2 Runtime（Win11 与多数 Win10 已自带，缺失时安装器会提示官方下载）；SSH 终端使用系统 OpenSSH 客户端；录屏的 FFmpeg 不随包分发，首次录屏时按提示下载（约 80MB）或使用系统已装的 FFmpeg。卸载时会询问是否删除全部本地数据；无论选哪种，SSH/会话/验证器等敏感数据都会清除，安装目录旁的「笔记」「录屏」文件夹都会保留。

## 构建 / 运行

```bat
cd native
build.bat
..\scripts\run_native.bat
..\scripts\selftest_native.bat
..\scripts\build_native_installer.bat
```

数据目录：`%LOCALAPPDATA%\DeskTidyNative\`

说明见 [docs/cpp-greenfield.md](docs/cpp-greenfield.md) 与 [native/README.md](native/README.md)。

第三方组件许可证见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)；发版流程见 [docs/RELEASING.md](docs/RELEASING.md)。

## 仓库结构

| 路径 | 内容 |
|------|------|
| `native/` | C++ 主程序（DeskTidy + DeskNote + deskTerm） |
| `assets/` | 共享资源（图标、fd 等；宠物帧与对话框在 `native/assets/`） |
| `installer/DeskTidy.iss` | 唯一安装包脚本（Inno Setup） |
| `scripts/` | 原生构建/自测、资源生成、站点上传 |
| `docs/` | 产品与迁移文档 |

## 版本

当前版本 **5.0.9**，以根目录 `VERSION` 文件为准。
