// NgxDepthSrvFmt.h —— 深度输入纹理格式 → 深度 SRV 视图格式的**纯映射层**
//                    （零 D3D 设备 / 零 NGX / 零全局 / 零 I/O / 零日志）。
//
// ============================================================================
// 这一层解决什么
// ============================================================================
// `NgxBackend.cpp` 的 `ensure_depth_src_srv()` 每帧把游戏的深度缓冲包成一张 SRV，供深度提取
// CS 读 t0。视图格式选错在这里是**运行期**失败：`CreateShaderResourceView` 返回
// `E_INVALIDARG (0x80070057)`，编译期零告警。D3D11 的规则是「视图格式必须与资源格式**同族**」：
//   · 资源是 `*_TYPELESS` ⇒ desc 里**必须**显式给一个同族的 typed 格式（desc 直接写 TYPELESS
//     资源自身的格式反而不行）；
//   · 资源已是 typed（如 `D32_FLOAT`）⇒ desc 里**只能**给同族格式。
//   ★ 「`_TYPELESS`」这个后缀只说明**该通道**不区分类型，不代表整个格式是 TYPELESS 资源格式：
//     `R24_UNORM_X8_TYPELESS`(46) 与 `R32_FLOAT_X8X24_TYPELESS`(21) 都是「深度通道已 typed、
//     只有 8 位 stencil 通道 TYPELESS」的格式，本身就是合法资源格式，也可以给自己当视图格式。
//     ★★ 这两格不只是「合法但冗余」—— 2026-12-03 的 E1 可建性矩阵实测：作资源格式时 `DS`/`DS|SRV`
//        两列 FAILED、`SRV`-only 列 **OK** ⇒ 资源建得出来这个前提成立；再给同格式视图建 SRV 属
//        D3D11 **恒等视图**（规格必成，本探针未单测这一步，属 E0）。⇒ 这两格**可达**，删行会砍掉它。
//     这两格在改动前就是这么用的，本表原样保留 —— 删行或换成 `X24_TYPELESS_G8_UINT` /
//     `X32_TYPELESS_G8X24_UINT` 都是**改行为**。
// 颜色侧有过同类事故：R8G8B8A8_TYPELESS(27) 漏映射 ⇒ 每帧 color SRV 建失败 ⇒ NGX 完全不出图；
// 开 HDR 时游戏给的是已 typed 的格式，缺陷被掩盖（2026-11-08 实测）。
// ★★ 由此留下两条硬结论（颜色侧的这段代码已在死代码清理中删除，结论必须留在这里）：
//   ① `default:` 把未知格式原样放行是 BLOCKER 形态 —— 凡**已知会出现**的 typed 格式都要显式列出；
//   ② 已确认会出现的恒等映射格式：R16G16B16A16_UNORM(11) / _SNORM(13) /
//      R10G10B10_XR_BIAS_A2_UNORM(89)（后者的 TYPELESS 孪生在 DXGI 里不存在）。
// 深度侧的形态更隐蔽：失败只让本帧 `return false`（fail-open 到原生），日志里连一行都没有。
//
// 原来这段是**内联在函数体里的 3+3 条 case 的 switch**，`default:` 直接猜 `R32_FLOAT`。
// 两个后果：
//   ① 猜错不可观测 —— 凡不在那 6 条 case 里的族都落到 default，视图非法 ⇒ 每帧放下整条
//      NGX 路径，而玩家只看到「超分没生效」；
//   ② 不可测 —— 格式选择埋在 `static bool` 函数体里，单测够不着（那条路径要真设备）。
//
// 本文件把它变成「一张表 + 一支纯函数」：表是唯一规格，函数只查表。调用点保留建视图 / 打日志
// / fail-open 这些副作用，因为它们属于既有失败终态，不是本层该管的事。
//
// ============================================================================
// 规则（**唯一规格**；`NgxDepthSrvFmtTest.cpp` 的期望表照此手抄，不反向调用本文件推期望）
// ============================================================================
//   命中   ⟺  texture 精确等于 kMappings[i].texture  ⇒  返回 kMappings[i].view，*mapped = true
//   未命中 ⟺  其余                                   ⇒  返回 kFallbackView，*mapped = false
//
// 为什么未命中还要返回一个**格式**、而不是 UNKNOWN 或「拒绝」：
//   · D3D11 没有「视图格式 = UNKNOWN ⇒ 用资源自带格式」这种语义（那是 desc 传 nullptr 的效果，
//     而调用点必须显式给出 MipLevels），返回 UNKNOWN 只会把一次可解释的失败变成不可解释的失败；
//   · 保底值必须是**改动前那一格**（R32_FLOAT），否则本层会顺手改变所有未登记族的既有结局，
//     那就不是「抽纯函数」而是「换行为」；每一族的结局要改，必须单独一行登记、单独取证。
// ★「改动前就是它」不等于「它是对的」：R32_FLOAT 视图对 `R16_TYPELESS`(53) 与两个
//   stencil-only 族（47 / 22）都是错族、必失败（真设备实测）；`D16_UNORM`(55) 更靠前一层就没救
//   （DSV 视图格式作资源格式时 SRV 必失败，换哪个视图都白搭）。要修是**扩表**的事；改保底值
//   只会把「一族失败」换成「另一族失败」。⇒ `mapped == false` 是调用方能拿到的**唯一**信号，
//   它让「走了保底分支」从不可观测变成可观测。
//
// 形参 `mapped` 可以为 nullptr（调用方只关心视图格式时）：本函数不写空指针，也不因此改变
// 返回值 —— 它只回答「这一格命中没有」，不是一个「必须先判空」的契约。
//
// ============================================================================
// 形态纪律
// ============================================================================
// · 依赖只有两个头：`<cstddef>`（std::size_t）与 `<dxgiformat.h>`（纯枚举，无 LIB、无 COM、
//   无设备）⇒ 任何 Windows 构建机都能编译并运行单测，不需要 GPU / 游戏 / NGX。
//   ★ 为什么另开一个头、而不塞进 `NgxParamMap.h`：后者的文件头明文规定它不 include dxgi.h
//     （那一层要能在裁剪了 D3D 头的检出下编译），把 DXGI_FORMAT 拉进去会破坏那条硬约束。
// · 表与函数都是 `inline constexpr`：主 target 与测试 target 各编译一次，头内定义不产生
//   重复符号；函数不读全局、不做 I/O、不加日志 ⇒ 可穷举。
// · 表长度不写死：`kMappingCount` 由 sizeof 推导，增删行只改表本身，调用方零改动。
//
// 2026-12-03（深度输入 SRV 格式映射）：新增。此前该映射内联在 `ensure_depth_src_srv()` 的
//   switch 里，`default:` 猜 R32_FLOAT 且失败无日志。

#pragma once

#include <cstddef>
#include <dxgiformat.h>

namespace ngx_depth_srv
{

// 一行 = 一个「输入族 → 视图格式」的映射。
//   texture：深度纹理自身的格式（`ID3D11Texture2D::GetDesc().Format` 的原值）
//   view   ：同族 SRV 视图格式（`D3D11_SHADER_RESOURCE_VIEW_DESC::Format` 该填的值）
struct Mapping
{
    DXGI_FORMAT texture;
    DXGI_FORMAT view;
};

// 表即规格。分族的理由见文件头；每行取的是「读深度分量」的那一个视图格式
// （例如 D24S8 族取 R24_UNORM_X8_TYPELESS，而不是只含 stencil 的 X24_TYPELESS_G8_UINT）。
inline constexpr Mapping kMappings[] = {
    // —— D24S8 族：24 位归一化深度 + 8 位 stencil ——
    {DXGI_FORMAT_R24G8_TYPELESS,        DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
    {DXGI_FORMAT_D24_UNORM_S8_UINT,     DXGI_FORMAT_R24_UNORM_X8_TYPELESS},
    {DXGI_FORMAT_R24_UNORM_X8_TYPELESS, DXGI_FORMAT_R24_UNORM_X8_TYPELESS},

    // —— D32S8 族：R32G8X24 布局。★ 不能用 R32_FLOAT 视图读深度分量 ——
    {DXGI_FORMAT_R32G8X24_TYPELESS,        DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
    {DXGI_FORMAT_D32_FLOAT_S8X24_UINT,     DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},
    {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS},

    // —— D32 族：32 位浮点深度（与 R32_TYPELESS(39) / R32_FLOAT(41) 同族）——
    // 这一行是**显式化**而不是修 bug：改动前的 default 恰好也猜 R32_FLOAT，结果相同。
    // 登记它的意义是把「这个族我们知道」写成事实，而不是靠 default 碰巧猜对；顺带让
    // mapped == false 不再对 40 号误报「走了保底」。
    {DXGI_FORMAT_D32_FLOAT, DXGI_FORMAT_R32_FLOAT},

    // —— D16 族：16 位归一化深度。★ 这两行的作用完全不同（E1 实测，见 §0 第 5 条）：
    //   · D16_UNORM(55) 是 DSV **视图**格式，以它为**资源格式**的纹理永远建不出 SRV（带上
    //     SHADER_RESOURCE bind 连资源都建不出来）⇒ 这一行是**必然失败路径的显式化**，改前改后
    //     都失败，登记它只是为了「这个族我们知道」+ 不让 unmapped 日志误报。
    //   · R16_TYPELESS(53) 才是真正可达的成功路径 —— 改动前它落 default 拿到 R32_FLOAT，
    //     实测 E_INVALIDARG；本行把它改成同族 R16_UNORM，实测 hr=0。**本批唯一改变可观察行为的一行。**
    {DXGI_FORMAT_D16_UNORM,    DXGI_FORMAT_R16_UNORM},
    {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_UNORM},
};

inline constexpr std::size_t kMappingCount = sizeof(kMappings) / sizeof(kMappings[0]);

// 未命中表时的视图格式。★ 恒等于改动前 `default:` 的那一格（行为等价要求，见文件头）。
inline constexpr DXGI_FORMAT kFallbackView = DXGI_FORMAT_R32_FLOAT;

// 纯函数：深度纹理格式 → SRV 视图格式。
//   texture_fmt：`GetDesc()` 拿到的原值（TYPELESS / D* / 同族 typed 都可能）
//   mapped     ：出参（可为 nullptr）。命中写 true，未命中写 false。
// 返回：命中时是表里的 view；未命中时是 kFallbackView。**永不返回 UNKNOWN、永不抛**。
inline constexpr DXGI_FORMAT depth_srv_format(DXGI_FORMAT texture_fmt, bool *mapped) noexcept
{
    for (std::size_t i = 0; i < kMappingCount; ++i)
    {
        if (kMappings[i].texture != texture_fmt)
            continue;
        if (mapped != nullptr)
            *mapped = true;
        return kMappings[i].view;
    }
    if (mapped != nullptr)
        *mapped = false;
    return kFallbackView;
}

} // namespace ngx_depth_srv
