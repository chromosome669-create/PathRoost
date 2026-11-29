# 路径坞 · PathRoost

轻量的 Windows 文件夹工作台。收藏常用目录，在同一窗口浏览和整理文件，并查看整个文件夹的大小。使用 C++17 和原生 Win32，可作为单个可执行文件运行。

![路径坞的收藏页，显示三个演示项目文件夹](docs/preview.png)

## 上手

在 Windows 11 x64 上解压便携版 ZIP，双击运行 `PathRoost.exe`。通过「添加文件夹」或拖放添加收藏。单击选中，双击进入文件夹或用系统默认应用打开文件。

- 浏览范围止于当前收藏根目录。返回上一级时恢复滚动位置，并选中刚退出的子文件夹。
- 按 `Ctrl+F` 筛选当前列表，`Esc` 清除筛选，`F5` 刷新。按 `Ctrl` 或 `Shift` 可以多选。
- 支持新建文件夹、重命名、复制、移动和回收。通过应用改名或移动成功后，相关收藏会同步更新。「移除收藏」只删除收藏记录。
- 底部显示总大小、磁盘占用和修改时间。大小统计包含子目录，跳过目录链接。遇到无法读取的部分时会显示「部分」。
- 收藏保存在当前用户的 `%LOCALAPPDATA%\FolderSpace\favorites.dat`。旧版「文件夹空间」的收藏可直接使用。关闭窗口即退出。

## Codex 和 DeepSeek Harness 工作空间

在首页点击「工作空间」，在 Codex 和 DeepSeek Harness 标签之间切换。路径坞会在后台读取两个应用登记的本地项目。同一目录可以在两个标签中各自显示，并保留各自的项目名称。双击进入文件夹，右键可加入收藏。按 `F5` 刷新。

路径坞从 Codex 的 `%USERPROFILE%\.codex\.codex-global-state.json` 和 DeepSeek Harness 的 `%USERPROFILE%\.dsh\storages\workspace.json` 提取项目名称和路径。若设置了 `CODEX_HOME` 或 `DSH_HOME`，相应应用会使用该目录。读取过程在本机完成，工作空间列表使用各应用的登记数据。

## 构建与打包

在 x64 MSVC 开发者命令提示符中运行以下命令。需要 MSVC 和 Windows SDK。

```powershell
pwsh -NoProfile -File build.ps1 -RunTests
pwsh -NoProfile -File package.ps1
```

也支持 LLVM-MinGW 的 Windows x64 UCRT 工具链。 [LLVM-MinGW releases](https://github.com/mstorsjo/llvm-mingw/releases)

```powershell
pwsh -NoProfile -File build.ps1 -LlvmBin 'C:\llvm-mingw\bin' -RunTests
pwsh -NoProfile -File package.ps1
```

`dist` 包含可执行文件、便携版 ZIP、源码 ZIP 和 SHA-256 校验值。构建中间文件保存在 `.build`。 [贡献说明](CONTRIBUTING.md)

## GitHub 下载与签名

下载便携版后，可用 PowerShell 计算 ZIP 的 SHA-256，与同一 Release 中 `SHA256SUMS.txt` 对应文件的那一行核对。

```powershell
Get-FileHash -LiteralPath '.\PathRoost-v0.2.1-windows-x64.zip' -Algorithm SHA256
```

SmartScreen 会评估下载文件和发布者的信誉。公开版本的签名、时间戳和打包步骤见维护文档。 [签署公开发布版](CONTRIBUTING.md#签署公开发布版) · [Microsoft SmartScreen 说明](https://learn.microsoft.com/windows/apps/package-and-deploy/smartscreen-reputation)

## English

PathRoost is a lightweight, native folder workspace for Windows 11 x64. Bookmark working folders, browse within a bookmark, filter the current list, manage files, and see total folder size and disk usage. Launch `PathRoost.exe` from the portable ZIP.

## 许可证

项目源代码使用 MIT 许可证。 [MIT 许可证](LICENSE) · [第三方说明](THIRD_PARTY_NOTICES.md)
