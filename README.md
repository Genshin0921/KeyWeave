# 织影 KeyWeave · OBS 绿幕插件

织影有摄像头和滤镜两个入口。**二选一，不叠加抠像**：

- **织影摄像头**：新增独立的摄像头来源。适合直接接 DY VCAM，让插件负责采集和抠像。添加来源后，通过 OBS「停靠窗口 → 织影抠像设置」调整中文参数。
- **织影抠像滤镜**：作为效果滤镜挂在已有视频来源上。支持一键生成参考图和手动导入。

验收范围为 Windows x64、OBS 30.0.2、Direct3D 11、1080×1920、SDR 绿幕和 60 fps。

## 构建

使用 Visual Studio 2022 x64 C++ 工具、Windows SDK、Python 3、OBS Studio 30.0.2 安装目录和同版本的 OBS 源码。从 [OBS Studio 30.0.2 上游](https://github.com/obsproject/obs-studio/tree/30.0.2) 取得源码，将 OBSHeaders 指向其 libobs 目录：

~~~powershell
python -m pip install -r requirements-build.txt
$OBS = 'C:\Program Files\obs-studio'
$Headers = 'C:\src\obs-studio-30.0.2\libobs'
$Qt = 'C:\src\obs-qt6-sdk'
.\obs_camera\build.ps1 -OBSDirectory $OBS -OBSHeaders $Headers -QtRoot $Qt
.\obs_filter\build.ps1 -OBSDirectory $OBS -OBSHeaders $Headers -QtRoot $Qt
~~~

两个模块各自的 build 目录包含 DLL 和数据资源，详见 [安装和回滚](docs/INSTALL-ROLLBACK.zh-CN.md)。构建只从 OBS 公共接口生成导入库，不加载原版插件。

## 本地安装器

安装器内的两个组件都包含经典和专业路线，安装时不需要另外解压专业预览包。已有场景仍默认使用经典路线。摄像头在「织影抠像设置 → 算法模型」切换；滤镜在自己的属性中切换。专业采用已测试的固定 SDR 绿幕预设，并不表示与原版在所有素材和选项上已经一致。

直接运行以上源码构建命令会得到经典模块。制作含专业路线的本地安装包，先用摄像头构建脚本的 `-ProfessionalShaderDirectory` 生成含专业资源的摄像头构建，再用滤镜构建脚本的 `-ProfessionalCameraBuild` 生成配套滤镜，最后将两者传给安装器构建脚本。安装器会检查并嵌入两个模块的专业资源。

专业路线构建依赖单独提供的着色器资源；如需启用 11n-head，还需用 `-HeadModelDirectory` 提供 ONNX 模型、ONNX Runtime 及配套许可文件。 当前源码不随仓库分发这些外部着色器、模型权重和运行库，不能仅凭仓库重建发布页中的完整专业安装包。

在 Windows **控制面板 → 程序 → 程序和功能**中卸载「织影 OBS 抠像插件」。请先退出 OBS。卸载移除安装的织影模块和运行资源，保留 OBS、场景集合、标定图和其他插件。1.5.2 及以前的安装先升级到 1.5.3，才会登记这个卸载入口。

参见 [摄像头停靠窗口与 Qt SDK](docs/CAMERA-DOCK.zh-CN.md)。
