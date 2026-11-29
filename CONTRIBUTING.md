# 贡献说明

使用 Windows 11 x64 和 C++17。构建与打包命令见 [README](README.md)。提交前运行 `build.ps1 -RunTests`。冒烟测试在独立临时目录中运行，覆盖文件操作、收藏持久化、浏览范围及目录大小统计。

改动窗口或文件操作时，用临时文件夹实测相关流程。建议随问题报告附上版本、Windows 版本、复现步骤和实际结果。截图和样例路径请使用测试数据。

更新版本时同步修改 `src/app.rc` 和 `src/app.manifest`。运行 `package.ps1` 生成便携版 ZIP、源码 ZIP 和 SHA-256 校验值。 [Windows 构建工作流](.github/workflows/windows.yml)

## 签署公开发布版

准备受信任的 Windows 代码签名证书和 Windows SDK 的 `signtool.exe`。以下命令按指纹从当前用户的个人证书库选取证书，给已构建的 EXE 添加 SHA-256 签名和 RFC 3161 时间戳，再生成发布 ZIP 和校验值。机器证书库可用 `-MachineStore` 指定。 [Microsoft SignTool 文档](https://learn.microsoft.com/en-us/windows/win32/seccrypto/signtool)

```powershell
pwsh -NoProfile -File sign.ps1 -CertificateThumbprint '你的证书指纹'
pwsh -NoProfile -File package.ps1 -RequireSignature
```

如果签名服务返回了单独的 EXE，可直接打包该文件。

```powershell
pwsh -NoProfile -File package.ps1 -SignedExecutable 'C:\path\to\signed\PathRoost.exe'
```

这两种发布命令都会验证用于打包的 EXE 副本具有有效的嵌入式 Authenticode 签名和时间戳。将 `dist/signed` 中本次生成的 Windows ZIP、源码 ZIP 和 `SHA256SUMS.txt` 一起上传到 GitHub Release。校验清单里的 `PathRoost.exe` 对应 Windows ZIP 内的文件。

SmartScreen 还会评估下载文件的信誉，新签名的版本也可能出现首次下载提示。 [SmartScreen 发布者说明](https://learn.microsoft.com/windows/apps/package-and-deploy/smartscreen-reputation)
