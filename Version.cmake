# ============================================================================
#  自有组件版本号 —— 全仓库**唯一事实源**（2026-09-28 用户要求，硬约束）
#
#  规则：**每次发版 ⇒ 所有【自有组件】的版本号一起同步迭代**，
#        某个组件本次一行未改，版本号也照样跟着走。
#  理由：任意两个组件搭配时，版本号一致即代表**同一批发版**。
#
#  自有组件（3 个，全部经本文件取版本）：
#      Dx11FsrBridge       -> Dx11FsrBridge.dll
#      AntiPlayerMosaic    -> AntiPlayerMosaic.dll
#      TextureLoader       -> TextureLoader.dll
#  非自有（上游分发，**不参与**本规则）：OptiScaler / ReShade / 3dmigoto /
#      DirectStorage / DLSS / FPS Unlocker —— 版本由
#      `SharedResources/upstream-versions.json` 记录并由
#      `tools/Update-UpstreamComponents.ps1` 校验。
#
#  用法（各组件 CMakeLists.txt 顶部）：
#      include("${CMAKE_CURRENT_SOURCE_DIR}/../Version.cmake")
#      project(<Name> VERSION ${FSR_SUITE_VERSION} LANGUAGES ... RC)
#
#  ⇒ 升版只改**下面这一行**：各组件 `.rc` 经 `configure_file` 生成的头读取，
#    不手写版本号。
#
#  ⇒ 发版时**只需改下面这一行**；改完用 `git grep -n FSR_SUITE_VERSION` 复核。
# ============================================================================
set(FSR_SUITE_VERSION 3.0.0.0)
