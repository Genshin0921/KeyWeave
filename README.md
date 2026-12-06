# 织影 KeyWeave · OBS 绿幕插件

同一套经典抠像有两个入口。**二选一，不叠加抠像**：

- **织影摄像头（KeyWeave Camera）**：新增独立的摄像头来源。适合直接接 DY VCAM，让插件负责采集和抠像。
- **织影抠像滤镜（KeyWeave Filter）**：作为效果滤镜挂在已有视频来源上。支持一键生成参考图和手动导入。

验收范围为 Windows x64、OBS 30.0.2、Direct3D 11、1080×1920、SDR 绿幕和 60 fps，不等于原版所有模式的复刻。

## 构建

使用 Visual Studio 2022 x64 C++ 工具、Windows SDK、Python 3、OBS Studio 30.0.2 安装目录和同版本的 OBS 源码。从 [OBS Studio 30.0.2 上游](https://github.com/obsproject/obs-studio/tree/30.0.2) 取得源码，将 OBSHeaders 指向其 libobs 目录：

~~~powershell
python -m pip install -r requirements-build.txt
$OBS = 'C:\Program Files\obs-studio'
$Headers = 'C:\src\obs-studio-30.0.2\libobs'
.\obs_camera\build.ps1 -OBSDirectory $OBS -OBSHeaders $Headers
.\obs_filter\build.ps1 -OBSDirectory $OBS -OBSHeaders $Headers
~~~

两个模块各自的 build 目录包含 DLL 和数据资源，详见 [安装和回滚](docs/INSTALL-ROLLBACK.zh-CN.md)。构建只从 OBS 公共接口生成导入库，不加载原版插件。

发布内容不包含 Fused 预览、第三方二进制、个人 OBS 配置、媒体、参考图或调试转储。


## Windows 安装器

从 [dist 目录](dist/) 下载 **KeyWeave-Setup-1.0.0-Win64.exe**。先退出 OBS；在安装器里选择摄像头、滤镜或两者，并选择含 bin/64bit/obs64.exe 的 OBS 根目录。它是本项目构建的未签名离线安装器；不附带 OBS 本体、第三方 SDK 或媒体。

从源码重新构建：先按上面的命令编译两个模块，再运行：

~~~powershell
.\installer\build.ps1 -CameraBuild .\obs_camera\build -FilterBuild .\obs_filter\build -OutputDirectory .\build-setup
~~~

从旧 CyanMirror 升级不需要删除旧来源。显示名称已改，底层来源 ID、模块文件名和参考图位置刻意保留。用户自己给现有 OBS 来源起的名字不会被覆盖。
