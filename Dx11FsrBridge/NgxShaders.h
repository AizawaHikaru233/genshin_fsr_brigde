#pragma once
// 2026-12-07：NGX 后端自写 ComputeShader 模块（深度提取 / motion 解码 / 合并变体）。
// 为什么从 NgxBackend.cpp 拆出：11 条 CS 编译、可选变体选型、常量缓冲上传与派发/解绑
// 只依赖 D3D11 + D3DCompile + FbShaderSource.h，与 NgxInstance 解耦；外移后保留
// ensure_depth_src_srv / ensure_motion_src_srv 在 NgxBackend.cpp 以维持既有日志守卫口径。

#include <cstdint>
#include <d3d11.h>

namespace ngxshaders
{

using LogErrorFn = void (*)(const wchar_t *, ...);

bool ensure_shaders(ID3D11Device *dev, bool use_reactive, LogErrorFn log_err);
bool ensure_pq_shaders(ID3D11Device *dev, bool use_reactive, LogErrorFn log_err);
bool ensure_downsample_shaders(ID3D11Device *dev, bool pq_linear, LogErrorFn log_err);
// 2026-12-25（DLSS SR 静态世界 FP32 运动矢量去量化）：独立懒编译与派发，失败绝不锁存主链。
bool ensure_dequant_mv_shader(ID3D11Device *dev, LogErrorFn log_err);
bool dispatch_dequant_upscale_mv_cs(ID3D11DeviceContext *ctx,
                                    ID3D11Device *dev,
                                    ID3D11ShaderResourceView *depth_srv,
                                    ID3D11ShaderResourceView *motion_raw_srv,
                                    ID3D11UnorderedAccessView *motion_uav,
                                    const float clip_to_prev_clip[16],
                                    std::uint32_t rw, std::uint32_t rh,
                                    LogErrorFn log_err = nullptr);
// 2026-12-25（DLSS SR 共享深度 1/4 JFA 前景布料深度补全）：独立懒编译与派发，失败绝不锁存主链。
bool ensure_cloth_depth_shaders(ID3D11Device *dev, LogErrorFn log_err);
bool dispatch_cloth_depth_repair_cs(ID3D11DeviceContext *ctx,
                                    ID3D11Device *dev,
                                    ID3D11ShaderResourceView *depth_srv,
                                    ID3D11ShaderResourceView *stencil_srv,
                                    ID3D11ShaderResourceView *motion_raw_srv,
                                    ID3D11UnorderedAccessView *depth_uav,
                                    std::uint32_t rw, std::uint32_t rh,
                                    ID3D11UnorderedAccessView *out_depth_flip = nullptr,
                                    bool *out_wrote_flip = nullptr,
                                    LogErrorFn log_err = nullptr);
bool merged_available() noexcept;
bool merged_pq_available() noexcept;
bool merged_pq_is_2uav() noexcept;
bool merged_is_2uav() noexcept;
bool motion_is_1uav() noexcept;
bool pq_available() noexcept;
bool downsample_available() noexcept;
bool downsample_pq_available() noexcept;
void on_device_lost() noexcept;
void detach_on_process_exit() noexcept;

void upload_cb(ID3D11DeviceContext *ctx, ID3D11Buffer *cb,
               float &cached_depth, float &cached_flip,
               float depth_scale, float flip);
void upload_motion_cb(ID3D11DeviceContext *ctx, ID3D11Buffer *motion_cb,
                      float &cached_flip, float flip);

void dispatch_depth_cs(ID3D11DeviceContext *ctx,
                       ID3D11ShaderResourceView *depth_src_srv,
                       ID3D11Buffer *cb,
                       ID3D11UnorderedAccessView *depth_uav,
                       std::uint32_t rw, std::uint32_t rh);
void dispatch_motion_cs(ID3D11DeviceContext *ctx,
                        ID3D11ShaderResourceView *motion_src_srv,
                        ID3D11Buffer *motion_cb,
                        ID3D11UnorderedAccessView *motion_uav,
                        ID3D11UnorderedAccessView *reactive_uav,
                        std::uint32_t rw, std::uint32_t rh);
bool dispatch_merged_cs(ID3D11DeviceContext *ctx,
                        ID3D11ShaderResourceView *depth_src_srv,
                        ID3D11ShaderResourceView *motion_src_srv,
                        ID3D11Buffer *cb,
                        ID3D11UnorderedAccessView *depth_uav,
                        ID3D11UnorderedAccessView *motion_uav,
                        ID3D11UnorderedAccessView *reactive_uav,
                        std::uint32_t rw, std::uint32_t rh,
                        ID3D11UnorderedAccessView *out_depth_flip = nullptr,
                        ID3D11UnorderedAccessView *out_mv_flip = nullptr);
// 2026-12-20（优化 B）：depth + motion (+ reactive?) + PQ 解码合并派发（t3=in_pq / u3=out_lin）。
// 返回 false（参数缺失 / 选中变体为空 / 3-UAV 缺 reactive UAV）时调用方必须回退原派发与独立解码。
bool dispatch_merged_pq_cs(ID3D11DeviceContext *ctx,
                           ID3D11ShaderResourceView *depth_src_srv,
                           ID3D11ShaderResourceView *motion_src_srv,
                           ID3D11ShaderResourceView *color_src_srv,
                           ID3D11Buffer *cb,
                           ID3D11UnorderedAccessView *depth_uav,
                           ID3D11UnorderedAccessView *motion_uav,
                           ID3D11UnorderedAccessView *reactive_uav,
                           ID3D11UnorderedAccessView *color_uav,
                           std::uint32_t rw, std::uint32_t rh,
                           ID3D11UnorderedAccessView *out_depth_flip = nullptr,
                           ID3D11UnorderedAccessView *out_mv_flip = nullptr);

// 2026-12-19：ST.2084 PQ ↔ 线性 HDR FP16（scRGB 80 nit = 1.0）编解码 CS（FbPqChain=1 时使用）。
// 失败（空指针/无 CS/零尺寸）返回 false，供调用方限频记日志并中止本帧回落原生。
bool dispatch_pq_decode_cs(ID3D11DeviceContext *ctx,
                           ID3D11ShaderResourceView *color_src_srv,
                           ID3D11UnorderedAccessView *color_uav,
                           std::uint32_t rw, std::uint32_t rh);
bool dispatch_pq_encode_cs(ID3D11DeviceContext *ctx,
                           ID3D11ShaderResourceView *output_srv,
                           ID3D11UnorderedAccessView *output_pq_uav,
                           std::uint32_t dw, std::uint32_t dh,
                           ID3D11UnorderedAccessView *hudless_flip_uav = nullptr);
// 2026-12-19：超采样 AA（>=1.0）Lanczos2 下采样 CS（SDR 通用与 HDR 线性+ST.2084 编解码合一）。
// 派发尺寸为目标 display 尺寸 dw×dh；失败（空指针/无 CS/零尺寸）返回 false。
bool dispatch_downsample_cs(ID3D11DeviceContext *ctx,
                            ID3D11ShaderResourceView *output_srv,
                            ID3D11UnorderedAccessView *output_dst_uav,
                            std::uint32_t dw, std::uint32_t dh,
                            ID3D11UnorderedAccessView *hudless_flip_uav = nullptr);
bool dispatch_downsample_pq_encode_cs(ID3D11DeviceContext *ctx,
                                      ID3D11ShaderResourceView *output_srv,
                                      ID3D11UnorderedAccessView *output_pq_uav,
                                      std::uint32_t dw, std::uint32_t dh,
                                      ID3D11UnorderedAccessView *hudless_flip_uav = nullptr);

} // namespace ngxshaders
