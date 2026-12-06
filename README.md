# 织影 KeyWeave · OBS 绿幕插件

同一套经典抠像有两个入口。**二选一，不叠加抠像**：

- **织影摄像头（KeyWeave Camera）**：新增独立的摄像头来源。适合直接接摄像头，让插件负责采集和抠像。通过 OBS「停靠窗口 → 织影抠像设置」调整中文参数。
- **织影抠像滤镜（KeyWeave Filter）**：作为效果滤镜挂在已有视频来源上。支持一键生成参考图和手动导入。

验收范围为 Windows x64、OBS 30.0.2、Direct3D 11、1080×1920、SDR 绿幕和 60 fps，不等于原版所有模式的复刻。

## 构建

使用 Visual Studio 2022 x64 C++ 工具、Windows SDK、Python 3、OBS Studio 30.0.2 安装目录和同版本的 OBS 源码。从 [OBS Studio 30.0.2 上游](https://github.com/obsproject/obs-studio/tree/30.0.2) 取得源码，将 OBSHeaders 指向其 libobs 目录：

~~~powershell
python -m pip install -r requirements-build.txt
$OBS = 'C:\Program Files\obs-studio'
$Headers = 'C:\src\obs-studio-30.0.2\libobs'
$Qt = 'C:\src\obs-qt6-sdk'
.\obs_camera\build.ps1 -OBSDirectory $OBS -OBSHeaders $Headers -QtRoot $Qt
.\obs_filter\build.ps1 -OBSDirectory $OBS -OBSHeaders $Headers
~~~

两个模块各自的 build 目录包含 DLL 和数据资源，详见 [安装和回滚](docs/INSTALL-ROLLBACK.zh-CN.md)。构建只从 OBS 公共接口生成导入库，不加载原版插件。

发布内容不包含 Fused 预览、第三方二进制、个人 OBS 配置、媒体、参考图或调试转储。

参见 [摄像头停靠窗口与 Qt SDK](docs/CAMERA-DOCK.zh-CN.md)。
