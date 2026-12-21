#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace paimon_image_menu
{

// ---- 功能开关与独立健康状态 ----
// 四个配置键全部默认关闭（0），与现有 RenderScaleMenu / RenderScaleCapUnlock 独立。
struct Config
{
    bool enabled = false;
    bool fps = false;
    bool aa = false;
    bool reshade = false;
};

enum class Health
{
    Disabled,
    Unknown,
    Ready,
    MissingDependency,
    HookUnavailable,
    Unsupported,
    ConfigError
};

struct HealthStatus
{
    Health menu = Health::Disabled;
    Health fps = Health::Disabled;
    Health aa = Health::Disabled;
    Health reshade = Health::Disabled;
};

struct Capabilities
{
    Health menu_hook = Health::Unknown;
    Health fps_unlocker = Health::Unknown;
    Health aa_backend = Health::Unknown;
    Health reshade_runtime = Health::Unknown;
};

HealthStatus evaluate_health(const Config &config, const Capabilities &caps) noexcept;

// ---- 超分控制者（单一控制者约束） ----
enum class SrOwner
{
    Unknown,
    Game,
    Bridge,
    OptiScaler,
    Conflict
};

enum class SrInputApi
{
    Unknown,
    D3D11,
    D3D12
};

// 仅在 Conflict 时锁定 AA 写入；Unknown / Game 允许写入（如从 SMAA 切到 DLSS，重启生效）。
bool can_write_sr(SrOwner owner) noexcept;

// ---- 选项与静态标签池 ----
enum class AaChoice
{
    Auto,
    Fsr2,
    Fsr3,
    Fsr4,
    Dlss
};

enum class AaDisplay
{
    Unknown,
    Auto,
    Fsr2,
    Fsr3,
    Fsr4,
    Dlss,
    Dlaa
};

struct AaObservation
{
    AaDisplay backend = AaDisplay::Unknown;
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
    std::uint32_t output_width = 0;
    std::uint32_t output_height = 0;
    std::optional<bool> dlaa_quality;
};

// DLAA 唯一判据：已确认后端为 DLSS、渲染/输出尺寸非零且严格相等、且实际档位为 DLAA。
// 0.999 对应 ratio ≈ 1.001（UltraQuality/MaxQuality），不得显示为 DLAA。
AaDisplay derive_aa_display(const AaObservation &actual) noexcept;

std::span<const std::uint32_t> fps_options() noexcept;
std::span<const AaChoice> aa_options() noexcept;

// 全部返回 constexpr 静态表视图（进程生命周期内有效，零动态分配）。
// 不支持的 FPS 值返回空视图；DLAA 不产生待生效标签（DLAA && pending 返回空视图）。
std::wstring_view fps_label(std::uint32_t fps, bool pending) noexcept;
std::wstring_view custom_fps_fallback_label(bool pending) noexcept;
std::wstring_view aa_label(AaDisplay value, bool pending) noexcept;
AaDisplay aa_target_label(AaChoice choice) noexcept;

// ---- FSR 4 策略（OptiScaler v0.9.5 [FSR] 段） ----
enum class Fsr4Update
{
    Auto,
    Disabled,
    Enabled
};

enum class Fsr4Int8
{
    Auto,
    Disabled,
    Force,
    ForceRdna2,
    ForceLite
};

struct Fsr4Policy
{
    Fsr4Update update = Fsr4Update::Auto;
    Fsr4Int8 int8 = Fsr4Int8::Auto;
    std::optional<std::uint32_t> upscaler_index;
};

// ---- 单文件配置事务 ----
enum class Error
{
    Ok,
    InvalidValue,
    Unsupported,
    FileNotFound,
    ReadFailed,
    InvalidFormat,
    DuplicateKey,
    MissingSection,
    MissingKey,
    ExternalChange,
    Busy,
    WriteFailed,
    ReplaceFailed,
    RollbackFailed
};

struct Result
{
    Error error = Error::Ok;
    std::uint32_t win32_error = 0;

    [[nodiscard]] bool ok() const noexcept
    {
        return error == Error::Ok;
    }
};

enum class FileKind
{
    BridgeIni,
    OptiScalerIni,
    ReShadeIni,
    FpsJson
};

enum class Key
{
    Ffx12Backend,
    Ffx12Version,
    Fsr4Update,
    Fsr4ForceEnableInt8,
    ToneMapUINits,
    GammaCorrection,
    FpsTarget
};

struct Snapshot
{
    FileKind kind = FileKind::BridgeIni;
    std::filesystem::path path;
    std::string bytes;
};

struct Edit
{
    Key key = Key::Ffx12Backend;
    std::string value;
};

struct Change
{
    Key key = Key::Ffx12Backend;
    std::optional<std::string> before;
    std::string after;
    bool created = false;
};

// 只能通过 prepare_transaction() 构造有效事务，防止外部篡改绕过键白名单与校验。
class Transaction
{
public:
    Transaction() = default;

    [[nodiscard]] bool valid() const noexcept
    {
        return m_valid;
    }

    [[nodiscard]] const Snapshot &before() const noexcept
    {
        return m_before;
    }

    [[nodiscard]] std::string_view after_bytes() const noexcept
    {
        return m_after;
    }

    [[nodiscard]] const std::vector<Change> &changes() const noexcept
    {
        return m_changes;
    }

private:
    bool m_valid = false;
    Snapshot m_before {};
    std::string m_after;
    std::vector<Change> m_changes;

    friend Result prepare_transaction(
        const Snapshot &snapshot,
        std::span<const Edit> edits,
        Transaction &out);
    friend Result commit(const Transaction &transaction);
    friend Result rollback(const Transaction &transaction);
};

[[nodiscard]] Result read_snapshot(
    FileKind kind,
    const std::filesystem::path &path,
    Snapshot &out);

[[nodiscard]] Result read_value(
    const Snapshot &snapshot,
    Key key,
    std::string &out);

[[nodiscard]] Result read_fsr4_policy(
    const Snapshot &snapshot,
    Fsr4Policy &out);

[[nodiscard]] Result prepare_transaction(
    const Snapshot &snapshot,
    std::span<const Edit> edits,
    Transaction &out);

// 注意：乐观并发检测属于尽力保护（模块内同路径串行化；跨进程竞争窗口通过替换备份尽力核验）。
[[nodiscard]] Result commit(const Transaction &transaction);
[[nodiscard]] Result rollback(const Transaction &transaction);

// ---- 防抖与 15 秒自动还原状态机（零 Sleep、零线程） ----
using TimePoint = std::chrono::steady_clock::time_point;

inline constexpr auto k_slider_debounce = std::chrono::milliseconds(300);
inline constexpr auto k_preview_timeout = std::chrono::seconds(15);

enum class PreviewAction
{
    None,
    Apply,
    Revert
};

struct PreviewState
{
    std::optional<TimePoint> apply_at;
    std::optional<TimePoint> revert_at;
};

void slider_changed(PreviewState &state, TimePoint now) noexcept;
void preview_applied(PreviewState &state, TimePoint now) noexcept;
void confirm_preview(PreviewState &state) noexcept;
PreviewAction poll_preview(PreviewState &state, TimePoint now) noexcept;

} // namespace paimon_image_menu
