#pragma once
// Dx11FsrBridge/NgxParamSpec.h
//
// NGX 参数规格表与编译期类型映射 —— header-only（2026-12-07 从 NgxParamGuard.h 拆出）。
// 本头只依赖 <cstddef> 与 third_party/ngx/nvsdk_ngx_params.h（零 <windows.h>/<d3d11.h> 依赖），
// NgxParamGuard.h 显式 #include 本头以保持下游调用方零改动。
// 本头已登记为 NgxShapeGuardTest.cpp 的 kFiles[10]（F_PARAMSPEC_H），供 T-15 校验 29 条规格表。

#include <cstddef>

#include "third_party/ngx/nvsdk_ngx_params.h"

namespace ngxguard
{

// ---- typed setter 表 ----
//
// 为什么需要这张表：NgxBackend.cpp 里调用点各自手写「参数名 + setter 后缀」容易配错
//   （例如名字是 Width、后缀却写成 f32），编译器不会报错，只会静默写进另一个槽。
//   本表把「参数名 → 期望的 C++ 类型 / 通道」集中成一份编译期输入：每个参数一个 constexpr 表项，
//   调用点把表项本身写成模板实参（set_typed<kParamWidth>），名字与 kind 都只来自表项。
//   表项被删或改名 ⇒ 调用点找不到标识符；表项 kind 与值的 C++ 类型不符 ⇒ static_assert 失败。
//
// 为什么用结构体表项做模板实参，而不是字符串或 const char *：MSVC 19.5x 的 C++20 拒绝把字符串
//   字面量绑定到 const char * / auto 模板参数（error C2672）。ParamSpec 是 structural type
//   （public 成员、字面量类型），表项可以整体作为模板实参。
//
// 为什么每个表项后面紧跟一条 static_assert：表项变量名（kParamWidth）与它初始化的宏
//   （NVSDK_NGX_Parameter_Width）是两处人类可写错的地方（复制粘贴最容易错）。这条断言让
//   「变量名说 Width、宏却是 Height」在编译期就红，而不是等参数写错槽才在游戏里表现出来。

enum class ParamKind : unsigned char
{
    unknown = 0,
    u32,
    i32,
    f32,
    tex
};

struct ParamSpec
{
    const char *name;
    ParamKind kind;
};

consteval bool same_name(const char *a, const char *b)
{
    if (a == nullptr || b == nullptr)
        return false;

    std::size_t i = 0;
    for (; a[i] != '\0' && b[i] != '\0'; ++i)
    {
        if (a[i] != b[i])
            return false;
    }
    return a[i] == '\0' && b[i] == '\0';
}

// 29 个参数各一个表项。名字必须用宏，不得改写成字符串字面量：宏与 NgxBackend.cpp 的调用点共享
//   同一份定义，字面量会造出第二份名字副本。
inline constexpr ParamSpec kParamWidth{NVSDK_NGX_Parameter_Width, ParamKind::u32};
static_assert(same_name(kParamWidth.name, NVSDK_NGX_Parameter_Width), "表项名与宏必须一致");
inline constexpr ParamSpec kParamHeight{NVSDK_NGX_Parameter_Height, ParamKind::u32};
static_assert(same_name(kParamHeight.name, NVSDK_NGX_Parameter_Height), "表项名与宏必须一致");
inline constexpr ParamSpec kParamOutWidth{NVSDK_NGX_Parameter_OutWidth, ParamKind::u32};
static_assert(same_name(kParamOutWidth.name, NVSDK_NGX_Parameter_OutWidth), "表项名与宏必须一致");
inline constexpr ParamSpec kParamOutHeight{NVSDK_NGX_Parameter_OutHeight, ParamKind::u32};
static_assert(same_name(kParamOutHeight.name, NVSDK_NGX_Parameter_OutHeight), "表项名与宏必须一致");
inline constexpr ParamSpec kParamSubrectWidth{
    NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, ParamKind::u32};
static_assert(same_name(kParamSubrectWidth.name, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamSubrectHeight{
    NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, ParamKind::u32};
static_assert(same_name(kParamSubrectHeight.name, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamPerfQualityValue{NVSDK_NGX_Parameter_PerfQualityValue, ParamKind::i32};
static_assert(same_name(kParamPerfQualityValue.name, NVSDK_NGX_Parameter_PerfQualityValue), "表项名与宏必须一致");
inline constexpr ParamSpec kParamCreateFlags{NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, ParamKind::u32};
static_assert(same_name(kParamCreateFlags.name, NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags), "表项名与宏必须一致");
inline constexpr ParamSpec kParamColor{NVSDK_NGX_Parameter_Color, ParamKind::tex};
static_assert(same_name(kParamColor.name, NVSDK_NGX_Parameter_Color), "表项名与宏必须一致");
inline constexpr ParamSpec kParamDepth{NVSDK_NGX_Parameter_Depth, ParamKind::tex};
static_assert(same_name(kParamDepth.name, NVSDK_NGX_Parameter_Depth), "表项名与宏必须一致");
inline constexpr ParamSpec kParamMotionVectors{NVSDK_NGX_Parameter_MotionVectors, ParamKind::tex};
static_assert(same_name(kParamMotionVectors.name, NVSDK_NGX_Parameter_MotionVectors), "表项名与宏必须一致");
inline constexpr ParamSpec kParamOutput{NVSDK_NGX_Parameter_Output, ParamKind::tex};
static_assert(same_name(kParamOutput.name, NVSDK_NGX_Parameter_Output), "表项名与宏必须一致");
inline constexpr ParamSpec kParamPresetDLAA{NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, ParamKind::i32};
static_assert(same_name(kParamPresetDLAA.name, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA), "表项名与宏必须一致");
inline constexpr ParamSpec kParamPresetQuality{NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, ParamKind::i32};
static_assert(same_name(kParamPresetQuality.name, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality), "表项名与宏必须一致");
inline constexpr ParamSpec kParamPresetBalanced{NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, ParamKind::i32};
static_assert(same_name(kParamPresetBalanced.name, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamPresetPerformance{
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, ParamKind::i32};
static_assert(same_name(kParamPresetPerformance.name, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamPresetUltraPerformance{
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, ParamKind::i32};
static_assert(same_name(kParamPresetUltraPerformance.name,
                        NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamPresetUltraQuality{
    NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, ParamKind::i32};
static_assert(same_name(kParamPresetUltraQuality.name, NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamJitterOffsetX{NVSDK_NGX_Parameter_Jitter_Offset_X, ParamKind::f32};
static_assert(same_name(kParamJitterOffsetX.name, NVSDK_NGX_Parameter_Jitter_Offset_X), "表项名与宏必须一致");
inline constexpr ParamSpec kParamJitterOffsetY{NVSDK_NGX_Parameter_Jitter_Offset_Y, ParamKind::f32};
static_assert(same_name(kParamJitterOffsetY.name, NVSDK_NGX_Parameter_Jitter_Offset_Y), "表项名与宏必须一致");
inline constexpr ParamSpec kParamMvScaleX{NVSDK_NGX_Parameter_MV_Scale_X, ParamKind::f32};
static_assert(same_name(kParamMvScaleX.name, NVSDK_NGX_Parameter_MV_Scale_X), "表项名与宏必须一致");
inline constexpr ParamSpec kParamMvScaleY{NVSDK_NGX_Parameter_MV_Scale_Y, ParamKind::f32};
static_assert(same_name(kParamMvScaleY.name, NVSDK_NGX_Parameter_MV_Scale_Y), "表项名与宏必须一致");
inline constexpr ParamSpec kParamReset{NVSDK_NGX_Parameter_Reset, ParamKind::i32};
static_assert(same_name(kParamReset.name, NVSDK_NGX_Parameter_Reset), "表项名与宏必须一致");
inline constexpr ParamSpec kParamExposureScale{NVSDK_NGX_Parameter_DLSS_Exposure_Scale, ParamKind::f32};
static_assert(same_name(kParamExposureScale.name, NVSDK_NGX_Parameter_DLSS_Exposure_Scale), "表项名与宏必须一致");
inline constexpr ParamSpec kParamPreExposure{NVSDK_NGX_Parameter_DLSS_Pre_Exposure, ParamKind::f32};
static_assert(same_name(kParamPreExposure.name, NVSDK_NGX_Parameter_DLSS_Pre_Exposure), "表项名与宏必须一致");
inline constexpr ParamSpec kParamFrameTimeDeltaInMsec{NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, ParamKind::f32};
static_assert(same_name(kParamFrameTimeDeltaInMsec.name, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec), "表项名与宏必须一致");
inline constexpr ParamSpec kParamBiasCurrentColorMask{
    NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, ParamKind::tex};
static_assert(same_name(kParamBiasCurrentColorMask.name, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask),
              "表项名与宏必须一致");
inline constexpr ParamSpec kParamRtxValue{NVSDK_NGX_Parameter_RTXValue, ParamKind::i32};
static_assert(same_name(kParamRtxValue.name, NVSDK_NGX_Parameter_RTXValue), "表项名与宏必须一致");
inline constexpr ParamSpec kParamIndicatorInvertYAxis{
    NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, ParamKind::i32};
static_assert(same_name(kParamIndicatorInvertYAxis.name, NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis),
              "表项名与宏必须一致");

template <ParamKind K>
struct KindValue;

template <>
struct KindValue<ParamKind::u32>
{
    using type = unsigned int;
};

template <>
struct KindValue<ParamKind::i32>
{
    using type = int;
};

template <>
struct KindValue<ParamKind::f32>
{
    using type = float;
};

template <>
struct KindValue<ParamKind::tex>
{
    using type = ID3D11Resource *;
};

template <ParamKind K>
using kind_value_t = typename KindValue<K>::type;

} // namespace ngxguard
