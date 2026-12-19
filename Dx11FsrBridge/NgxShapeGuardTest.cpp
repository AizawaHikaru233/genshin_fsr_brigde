// NgxShapeGuardTest.cpp —— NGX 决策层的结构形状回归守卫（零依赖，只读源码文本）。
//
// 为什么需要它：NgxParamMapTest / NgxProviderPickTest / NgxFeatureGateTest 已经把三个纯决策模块的
//   **行为契约**钉死了，但那些「结构约束」此前只能靠人读代码核对，一条可执行断言都没有：
//     · 34 处厂商守卫调用点必须有 33 处紧跟观测宏；
//     · 判定位 4 / 8 的比较只许出现在 NgxFeatureGate.h；
//     · CreateFeatureInputKey 的六个字段集（结构体声明 / 比较链 / 单测扰动 / 填值点 /
//       两条 key 日志实参）必须相等；
//     · resolve_create_quality 的三处调用点必须同源、且定义侧形参顺序不许对调；
//     · 20 个日志标记的集合只许不缩；
//     · release_all 的两处发射点必须是「exchange(true) 收值 + if (!<变量>) 才打日志」。
//   本项目已两次因「人读核对」放过错误（自引用行号过半失效；同一周三处更正上一提交的论断）
//   ⇒ 把「一组源文件对一份形状规格」变成会变红的断言是有先例的做法：NgxProviderPickTest 里已经有
//   一份「手抄重构前内联逻辑当 oracle、逐格比对」的一维差分台，本文件把同一套路推广到形状层面。
//
// 断言风格与同目录四个单测一致：自计数 + 失败行 + int main 返回非零即失败，不引第三方框架。
//
// 本文件不读运行期状态，只做两类事：
//   (1) 契约检查（T-0）：ngx_gate::decide 与 ngx_gate::refusal_reason 必须同集（不读源码）；
//   (2) 源码文本扫描（T-1…T-17、T-19）：19 条形状规格。
//   ⇒ 它不能替代实机验证，也不声称任何行为等价：形状未退化 ≠ 行为正确。
//
// 证据自证（一个从不变红的判据与没有判据等价）：
//   · --selfcheck：在**内存副本**上对真实源码施加 46 个变异，逐个断言「变红集合 == 期望集合」；
//   · --lexselftest：9 个剥注释器样例（字符串里出现注释符、原始字符串必须 FAIL 等）；
//   · fail-closed：源目录空 / 缺文件 / 头尾内容锚点失配或尾锚距末尾超限一律 FAIL，绝不「读到 0 行 ⇒ 0 命中 ⇒ 通过」；
//   · 正对照：每条「0 命中」判据都配一条「同一正则在有命中处必须命中」的对照；
//   · 期望值 ±1 标定：T-8 的每个名字 +1 必须红、-1 必须绿，用来证明判据方向是「只许不减」。
//
// 用法：
//   NgxShapeGuardTest <源码目录>                扫描真实源码，全绿返回 0
//   NgxShapeGuardTest --selfcheck <源码目录>    先跑真实源码，再跑 46 个内存变异 + fail-closed + ±1 标定
//   NgxShapeGuardTest --lexselftest             只跑剥注释器的 9 个样例
//   源码目录缺失时按 argv[1] → __FILE__ 所在目录 → 环境变量 NGX_SOURCE_DIR 三条兜底，全失败即 FAIL；
//   argv[1] 给了但不可用时会打一行 warning 再兜底（不许「静默换目录、来源只在最后一行」）。

#include "NgxFeatureGate.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{

// ===========================================================================
// 一、失败收集：quiet = 自证模式下只收集不打印（同一二进制要跑十几轮）
// ===========================================================================
struct Ctx
{
    bool quiet = false;
    int fails = 0;
    std::vector<std::string> msgs;

    void note(const std::string &s) const
    {
        if (!quiet)
            std::printf("%s\n", s.c_str());
    }

    void bad(const char *id, const std::string &s)
    {
        ++fails;
        msgs.push_back(std::string(id) + ": " + s);
        if (!quiet)
            std::printf("  FAIL %s: %s\n", id, s.c_str());
    }
};

// ===========================================================================
// 二、字符串工具
// ===========================================================================
std::string trim_copy(const std::string &s)
{
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
        ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

bool is_blank(const std::string &s)
{
    for (char c : s)
    {
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n')
            return false;
    }
    return true;
}

bool has(const std::string &s, const char *needle)
{
    return s.find(needle) != std::string::npos;
}

// 子串出现次数（不是行数）：T-5 的「出现总数」与 T-11 的「恰好 1 次」用这个口径。
size_t occurrences(const std::string &s, const char *needle)
{
    const size_t n = std::strlen(needle);
    if (n == 0)
        return 0;
    size_t count = 0;
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos)
    {
        ++count;
        pos += n;
    }
    return count;
}

// 把连续空白压成单个空格并去掉首尾空白。用途：T-7 判据 b2 的「三行拼接后逐字比较」。
std::string collapse_ws(const std::string &s)
{
    std::string out;
    bool pending_space = false;
    for (char c : s)
    {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space)
        {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(c);
    }
    return out;
}

// 行是否匹配；正则只用于单行文本，故 ^ 就是行首。
bool line_matches(const std::string &line, const std::regex &re)
{
    return std::regex_search(line, re);
}

// 收集一行里某个正则的**全部**捕获组 1（T-6 的字段名提取）。
void collect_group1(const std::string &line, const std::regex &re, std::set<std::string> &out)
{
    for (std::sregex_iterator it(line.begin(), line.end(), re), end; it != end; ++it)
        out.insert((*it)[1].str());
}

// 行号区间（含两端）：T-6 需要限定作用域。
struct Span
{
    size_t begin = 0;
    size_t end = 0;
    bool valid = false;
};

// ===========================================================================
// 三、剥注释器（整套扫描的唯一前置件）
//
// 规则（逐字符状态机，只认 ASCII；UTF-8 续字节 >= 0x80 永不与 ASCII 定界符冲突 ⇒ 对中文注释天然安全）：
//   1. 双斜杠到行尾 ⇒ 丢弃；
//   2. 斜杠星号到 星号斜杠 ⇒ 丢弃，但**保留换行**（逐物理行处理天然保留，否则报错行号全错）；
//   3. 普通字符串 "..." / 字符字面量 '...' / 宽串 L"..." ⇒ 整体保留，内部不参与注释判定
//      （双斜杠出现在字符串里不得吃掉后续代码）；反斜杠转义按 C++ 规则跳过下一个字符；
//   4. 字符串**之外**遇到原始字符串字面量（R" + 可选定界符 + 左括号）⇒ 立即 FAIL 并打印行号。
//      本状态机不处理原始字符串，一旦出现就不再保证正确 ⇒ 静默跳过 = 假绿。
//      ★ 必须按「R" + 定界符 + (」判定，**不能**只查「R 后跟双引号」：白名单文件里裸 R 加双引号
//      有 3 处全是 HDR 加双引号的子串（两处在字符串里、一处在注释里），只查两个字符会在那 3 处假红。
//   5. 不实现反斜杠续行拼接：白名单 11 个文件里「以反斜杠结尾且含注释符」的行实测 0 行，
//      而续行拼接会引入「逻辑行 ↔ 物理行」两套坐标（报错行号会偏）。已知后果写清：若有人写出
//      「行注释 + 反斜杠换行 + 代码」，下一行不会被当注释 ⇒ 漏剥（多命中、更容易红），不会造成假绿。
//   6. 判定顺序：先判「当前是否在字符串 / 字符字面量内」，再判原始字符串。已经在字符串里时，
//      R 加双引号只是字符串内容（例如日志里打 R"(x)），不触发规则 4，也不触发规则 1 / 2。
//
// 输出：out[i] = 第 i 行（0 基）剥注释后的文本；原始行另存，报错时打印原文。
// ===========================================================================
bool strip_comments(const std::vector<std::string> &raw_lines, std::vector<std::string> &out,
                    std::string &err)
{
    out.clear();
    out.reserve(raw_lines.size());
    bool in_block = false;
    for (size_t li = 0; li < raw_lines.size(); ++li)
    {
        const std::string &s = raw_lines[li];
        std::string o;
        o.reserve(s.size());
        // 字符串 / 字符字面量都不跨物理行（不实现续行拼接）⇒ 每行重置。
        bool in_str = false;
        bool in_chr = false;
        size_t i = 0;
        while (i < s.size())
        {
            const char c = s[i];
            if (in_block)
            {
                if (c == '*' && i + 1 < s.size() && s[i + 1] == '/')
                {
                    in_block = false;
                    i += 2;
                    continue;
                }
                ++i;
                continue;
            }
            if (in_str || in_chr)
            {
                o.push_back(c);
                if (c == '\\')
                {
                    // 转义：原样保留下一个字符，且它不参与定界符判定。
                    if (i + 1 < s.size())
                    {
                        o.push_back(s[i + 1]);
                        i += 2;
                        continue;
                    }
                    ++i;
                    continue;
                }
                if (in_str && c == '"')
                    in_str = false;
                else if (in_chr && c == '\'')
                    in_chr = false;
                ++i;
                continue;
            }
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '/')
                break; // 行注释：丢弃本行剩余
            if (c == '/' && i + 1 < s.size() && s[i + 1] == '*')
            {
                in_block = true;
                i += 2;
                continue;
            }
            if (c == '"')
            {
                in_str = true;
                o.push_back(c);
                ++i;
                continue;
            }
            if (c == '\'')
            {
                in_chr = true;
                o.push_back(c);
                ++i;
                continue;
            }
            if (c == 'R' && i + 1 < s.size() && s[i + 1] == '"')
            {
                // 字符串之外：R" + 可选定界符 + ( ⇒ 原始字符串字面量 ⇒ 本剥注释器不处理，FAIL。
                size_t j = i + 2;
                while (j < s.size() && s[j] != '(' && s[j] != ')' && s[j] != '\\' && s[j] != ' ' &&
                       s[j] != '\t')
                    ++j;
                if (j < s.size() && s[j] == '(')
                {
                    err = "原始字符串字面量出现在第 " + std::to_string(li + 1) +
                          " 行：本扫描的剥注释器不处理原始字符串，出现即不再保证正确";
                    return false;
                }
            }
            o.push_back(c);
            ++i;
        }
        out.push_back(o);
    }
    return true;
}

// 从 from 之后找第一个「剥注释后非空白」的行（0 基索引）。
bool next_nonblank(const std::vector<std::string> &lines, size_t from, size_t &found)
{
    for (size_t j = from + 1; j < lines.size(); ++j)
    {
        if (!is_blank(lines[j]))
        {
            found = j;
            return true;
        }
    }
    return false;
}

// 向上找最近的「列 0 起头、且不是单独的 { / } / };」的行 —— 即所在函数或类型的最外层声明行。
bool enclosing_top_level_line(const std::vector<std::string> &lines, size_t idx, size_t &found)
{
    size_t j = idx;
    while (j > 0)
    {
        --j;
        const std::string &l = lines[j];
        if (is_blank(l))
            continue;
        if (l[0] == ' ' || l[0] == '\t')
            continue;
        const std::string t = trim_copy(l);
        if (t == "{" || t == "}" || t == "};")
            continue;
        found = j;
        return true;
    }
    return false;
}

// 找「从 start 行开始、到下一个列 0 的右花括号为止」的作用域（含两端）。
bool block_span(const std::vector<std::string> &lines, size_t start, Span &span)
{
    span.begin = start;
    span.end = start;
    span.valid = false;
    for (size_t j = start + 1; j < lines.size(); ++j)
    {
        if (!lines[j].empty() && lines[j][0] == '}' && trim_copy(lines[j]) == "}")
        {
            span.end = j;
            span.valid = true;
            return true;
        }
    }
    return false;
}

// 找「static StepResult dispatch_step_<name>(DispatchContext &c)」签名行，再用 block_span 定函数体。
// ★ 右花括号判据**直接复用 block_span**（列 0 且 trim 后恰好 "}"）：若按 trim_copy 比较，会停在第一个
//   缩进的内层 } ⇒ span 变短 ⇒ 腿 d / h 在**正确实现**上必红（SDS_STAGE5B §7.1 / R14 实测 14 条红）。
static bool step_span(const std::vector<std::string> &raw, const std::vector<std::string> &stripped,
                      const std::string &name, Span &span, std::string &err)
{
    const std::string sig = "static StepResult dispatch_step_" + name + "(DispatchContext &c)";
    size_t hits = 0;
    size_t begin = 0;
    for (size_t i = 0; i < stripped.size(); ++i)
    {
        if (trim_copy(stripped[i]) == sig)
        {
            ++hits;
            begin = i;
        }
    }
    if (hits != 1)
    {
        err = "签名 [" + sig + "] 命中 " + std::to_string(hits) + " 行（要求恰好 1 行）";
        return false;
    }
    if (!block_span(raw, begin, span))
    {
        err = "[" + sig + "] 之后找不到列 0 的 }（block_span 口径）";
        return false;
    }
    return true;
}

// kDispatchSteps 表的区间：起点是定义行，终点是 "};"（不是 "}" ⇒ block_span 不适用）。
static bool table_span(const std::vector<std::string> &stripped, Span &span, std::string &err)
{
    const char *const sig = "static constexpr DispatchStepFn kDispatchSteps[] = {";
    size_t hits = 0;
    size_t begin = 0;
    for (size_t i = 0; i < stripped.size(); ++i)
    {
        if (trim_copy(stripped[i]) == sig)
        {
            ++hits;
            begin = i;
        }
    }
    if (hits != 1)
    {
        err = std::string("kDispatchSteps 定义行命中 ") + std::to_string(hits) + " 行（要求恰好 1 行）";
        return false;
    }
    for (size_t j = begin + 1; j < stripped.size(); ++j)
    {
        if (trim_copy(stripped[j]) == "};")
        {
            span.begin = begin;
            span.end = j;
            span.valid = true;
            return true;
        }
    }
    err = "kDispatchSteps 之后找不到 };";
    return false;
}

// 定位 NgxBackend.cpp 中的 struct DispatchContext { ... };（fail-closed：定义行必须恰好 1 行，
// 且结束行必须是列 0 的 "};"，避免内部嵌套声明或大括号初始化提前截断）。
static bool find_dispatch_context_span(const std::vector<std::string> &st, Span &span, std::string &err)
{
    span.valid = false;
    std::vector<size_t> defs;
    for (size_t i = 0; i < st.size(); ++i)
    {
        if (trim_copy(st[i]) == "struct DispatchContext")
            defs.push_back(i);
    }
    if (defs.size() != 1)
    {
        err = "struct DispatchContext 定义行实测 " + std::to_string(defs.size()) + " 行（期望 1）";
        return false;
    }
    const size_t begin = defs[0];
    for (size_t j = begin + 1; j < st.size(); ++j)
    {
        if (!st[j].empty() && st[j][0] == '}' && trim_copy(st[j]) == "};")
        {
            span.begin = begin;
            span.end = j;
            span.valid = true;
            return true;
        }
    }
    err = "第 " + std::to_string(begin + 1) + " 行的 struct DispatchContext 未找到列 0 的 };";
    return false;
}

// ===========================================================================
// 四、输入白名单 + 头尾内容锚点身份校验（fail-closed 的闸门）
//
// 口径：位置 = 相对「源码目录」的文件名 —— 这 11 个文件同处一个目录（与 CMakeLists 同级），
//       故源码目录就是这个目录本身，不是仓库根（add_test 传 ${CMAKE_CURRENT_SOURCE_DIR}）。
// 身份校验（替代早期易漂移的精确物理行数基线）：
//   ① 文件存在且非空；
//   ② head_anchor 与 tail_anchor 在未剥注释原文（src.raw[i]）上整行 trim 后各恰好命中 1 次；
//   ③ head_idx < tail_idx（顺序正确）；
//   ④ 尾锚距文件末尾不超过 kTailMaxDistanceFromEof（10）行（防末尾截断或追加大段未知内容）。
//   边界说明：7 个生产文件尾锚均位于末行（距离 0），截断 1 行即红；4 个 *Test.cpp 尾锚为
//   std::printf(...)（距离 2–4 行），单删末尾 `}` 会由编译/T-11 兜底。
// ===========================================================================
struct FileSpec
{
    const char *rel;
    const char *head_anchor;
    const char *tail_anchor;
};

constexpr int kTailMaxDistanceFromEof = 10;

const FileSpec kFiles[] = {
    {"NgxBackend.cpp", "namespace ngx {", "} // namespace ngx"},                                             // 0
    {"NgxParamMap.h", "namespace ngx_param_map", "} // namespace ngx_param_map"},                           // 1
    {"NgxParamMap.cpp", "namespace ngx_param_map", "} // namespace ngx_param_map"},                         // 2
    {"NgxParamGuard.h", "namespace ngxguard", "} // namespace ngxguard"},                                   // 3
    {"NgxProviderPick.h", "namespace ngx_provider_pick", "} // namespace ngx_provider_pick"},               // 4
    {"NgxFeatureGate.h", "namespace ngx_gate", "} // namespace ngx_gate"},                                  // 5
    {"NgxParamMapTest.cpp", "#include \"NgxParamMap.h\"",
     "std::printf(\"=== %d checks, %d failures ===\\n\", g_checks, g_failures);"},                          // 6
    {"NgxProviderPickTest.cpp", "#include \"NgxProviderPick.h\"",
     "std::printf(\"NgxProviderPickTest: %d checks, %d failures\\n\", g_checks, g_failures);"},             // 7
    {"NgxFeatureGateTest.cpp", "#include \"NgxFeatureGate.h\"",
     "std::printf(\"NgxFeatureGateTest: %d checks, %d failures\\n\", g_checks, g_failures);"},              // 8
    {"NgxDepthSrvFmtTest.cpp", "#include \"NgxDepthSrvFmt.h\"",
     "std::printf(\"NgxDepthSrvFmtTest: %d checks, %d failures\\n\", g_checks, g_failures);"},              // 9
    {"NgxParamSpec.h", "namespace ngxguard", "} // namespace ngxguard"},                                    // 10
};
constexpr int kFileCount = 11;

// T-19 的 12 个步骤函数名（顺序 = kDispatchSteps 表内顺序 = 执行顺序，SDS_STAGE5B §2.2）。
// 判据与变异都从这份名册派生：改名 / 少一项 / 换顺序都会在 T-19 上变红。
const char *kStepNames[12] = {
    "passthrough", "prologue",     "release_gate", "init",   "instance", "pool",
    "zerocopy",    "feature",      "shaders",      "inputs", "params",   "eval",
};

enum FileIndex
{
    F_BACKEND = 0,
    F_PARAMMAP_H,
    F_PARAMMAP_CPP,
    F_GUARD_H,
    F_PROVIDERPICK_H,
    F_FEATUREGATE_H,
    F_PARAMMAP_TEST,
    F_PROVIDERPICK_TEST,
    F_FEATUREGATE_TEST,
    F_DEPTHSRVFMT_TEST,
    F_PARAMSPEC_H,
};

static_assert(static_cast<int>(sizeof(kFiles) / sizeof(kFiles[0])) == kFileCount,
              "kFiles[] 条数与 kFileCount 必须一致：漏改 kFileCount ⇒ src.raw[i] 越界");
static_assert(F_PARAMSPEC_H + 1 == kFileCount, "FileIndex 越界：kFileCount 没跟着改");

struct Sources
{
    std::vector<std::string> raw[kFileCount];
    std::vector<std::string> stripped[kFileCount];
};

// 按 LF 读行；丢掉 CR。文件以换行结尾时不产生额外空行（与 git show 的行数口径一致）。
bool read_lines(const std::filesystem::path &path, std::vector<std::string> &lines, std::string &err)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        err = "无法打开 " + path.string();
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    lines.clear();
    size_t start = 0;
    while (start < text.size())
    {
        size_t nl = text.find('\n', start);
        if (nl == std::string::npos)
        {
            std::string piece = text.substr(start);
            if (!piece.empty() && piece.back() == '\r')
                piece.pop_back();
            lines.push_back(piece);
            break;
        }
        std::string piece = text.substr(start, nl - start);
        if (!piece.empty() && piece.back() == '\r')
            piece.pop_back();
        lines.push_back(piece);
        start = nl + 1;
    }
    return true;
}

bool restrip(Sources &src, std::string &err)
{
    for (int i = 0; i < kFileCount; ++i)
    {
        if (!strip_comments(src.raw[i], src.stripped[i], err))
        {
            err = std::string(kFiles[i].rel) + ": " + err;
            return false;
        }
    }
    return true;
}

// 三条 fail-closed 闸门一次装齐：缺文件 / 头尾锚点校验失败 / 剥注释失败 ⇒ 一律 FAIL 并打印实测值。
bool load_sources(const std::filesystem::path &dir, Sources &src, std::string &err)
{
    std::string missing;
    int missing_count = 0;
    for (int i = 0; i < kFileCount; ++i)
    {
        const std::filesystem::path p = dir / kFiles[i].rel;
        if (!std::filesystem::exists(p))
        {
            missing += " ";
            missing += kFiles[i].rel;
            ++missing_count;
            continue;
        }
        if (!read_lines(p, src.raw[i], err))
        {
            err = std::string(kFiles[i].rel) + ": " + err;
            return false;
        }
        const int actual = static_cast<int>(src.raw[i].size());
        if (actual == 0)
        {
            err = std::string(kFiles[i].rel) + ": 文件为空（0 行），拒绝继续扫描（fail-closed）";
            return false;
        }
        int head_hits = 0;
        int tail_hits = 0;
        int head_idx = -1;
        int tail_idx = -1;
        for (int line_idx = 0; line_idx < actual; ++line_idx)
        {
            const std::string t = trim_copy(src.raw[i][static_cast<size_t>(line_idx)]);
            if (t == kFiles[i].head_anchor)
            {
                ++head_hits;
                head_idx = line_idx;
            }
            if (t == kFiles[i].tail_anchor)
            {
                ++tail_hits;
                tail_idx = line_idx;
            }
        }
        if (head_hits != 1)
        {
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                          "%s: 头锚命中 %d 次（期望恰好 1 次）: %s",
                          kFiles[i].rel, head_hits, kFiles[i].head_anchor);
            err = buf;
            return false;
        }
        if (tail_hits != 1)
        {
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                          "%s: 尾锚命中 %d 次（期望恰好 1 次）: %s",
                          kFiles[i].rel, tail_hits, kFiles[i].tail_anchor);
            err = buf;
            return false;
        }
        if (head_idx >= tail_idx)
        {
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                          "%s: 头尾锚顺序倒置（head=%d, tail=%d）",
                          kFiles[i].rel, head_idx + 1, tail_idx + 1);
            err = buf;
            return false;
        }
        const int dist_from_eof = actual - 1 - tail_idx;
        if (dist_from_eof > kTailMaxDistanceFromEof)
        {
            char buf[512];
            std::snprintf(buf, sizeof(buf),
                          "%s: 尾锚距文件末尾 %d 行，超过上限 %d 行（第 %d / 共 %d 行）",
                          kFiles[i].rel, dist_from_eof, kTailMaxDistanceFromEof, tail_idx + 1, actual);
            err = buf;
            return false;
        }
    }
    if (missing_count == kFileCount)
    {
        err = std::to_string(kFileCount) + " 个输入文件全部缺失（源目录: " + dir.string() + "）";
        return false;
    }
    if (missing_count > 0)
    {
        err = "缺 " + std::to_string(missing_count) + " 个输入文件:" + missing;
        return false;
    }
    return restrip(src, err);
}

// 源目录三条兜底：argv → __FILE__ 所在目录 → 环境变量 NGX_SOURCE_DIR。任一成功即用，全失败即 FAIL。
bool dir_has_all_files(const std::filesystem::path &dir)
{
    for (int i = 0; i < kFileCount; ++i)
    {
        if (!std::filesystem::exists(dir / kFiles[i].rel))
            return false;
    }
    return true;
}

// 读环境变量。不用 std::getenv：MSVC 把它标成 C4996 弃用告警（/W3 下每个引用都刷一行），
//   _dupenv_s 同时把「变量不存在」这一情形显式表达出来，比「返回 nullptr」更不容易被漏判。
bool read_env(const char *name, std::string &out)
{
    char *value = nullptr;
    size_t len = 0;
    if (_dupenv_s(&value, &len, name) != 0 || value == nullptr)
        return false;
    out.assign(value);
    std::free(value);
    return true;
}

bool resolve_source_dir(const std::string &argv_dir, std::filesystem::path &out, std::string &how,
                        std::string &err)
{
    std::string tried;
    if (!argv_dir.empty())
    {
        const std::filesystem::path p(argv_dir);
        tried += "\n  argv[1] = " + p.string();
        if (std::filesystem::is_directory(p) && dir_has_all_files(p))
        {
            out = p;
            how = "argv[1]";
            return true;
        }
        tried += " （不是目录或缺文件）";
        // ★ 不许静默回退：调用方给了目录却被忽略时，只有「来源:」那一行能看出换了目录，
        //   而它长得像正常输出（实测：传一个缺文件的目录仍然 EXIT=0）。这里必须显式说一声。
        std::printf("warning: argv[1] = %s 不可用（不是目录或缺必需文件），改用后面的兜底\n",
                    p.string().c_str());
    }
    {
        std::error_code ec;
        std::filesystem::path p(__FILE__);
        p = p.parent_path();
        if (!p.is_absolute())
            p = std::filesystem::absolute(p, ec);
        tried += "\n  __FILE__ 目录 = " + p.string();
        if (std::filesystem::is_directory(p) && dir_has_all_files(p))
        {
            out = p;
            how = "__FILE__";
            return true;
        }
        tried += " （不是目录或缺文件）";
    }
    std::string env_value;
    if (read_env("NGX_SOURCE_DIR", env_value))
    {
        const std::filesystem::path p(env_value);
        tried += "\n  环境变量 NGX_SOURCE_DIR = " + p.string();
        if (std::filesystem::is_directory(p) && dir_has_all_files(p))
        {
            out = p;
            how = "NGX_SOURCE_DIR";
            return true;
        }
        tried += " （不是目录或缺文件）";
    }
    else
    {
        tried += "\n  环境变量 NGX_SOURCE_DIR = <未设置>";
    }
    err = "三条源目录兜底全部失败，无法定位 " + std::to_string(kFileCount) + " 个输入文件:" + tried;
    return false;
}

// ===========================================================================
// 五、T-0：判定表与原因串必须同集（不读源码，只调纯函数）
//
// 契约：decide(proxy=0, ok=1, raw) 判 Refuse ⇒ refusal_reason(raw) 不得是兜底串；反之亦然。
//   两侧是**两张独立的表**（判定表 + 原因表），只测一侧漏掉「判定改了、原因没跟上」。
// raw 取值域：0..63 全枚举（判定只看 4 / 8，但全枚举能抓住「顺手把别的位也判进来」）
//             + 0x100 + 0xFFFFFFFF（越界位）。
// 正对照：取值域里判 Refuse 的**恰好 2 个**（4 与 8）。若有人把实现改成「非 0 即拒绝」，这里立刻红。
// ===========================================================================
bool check_t0(Ctx &c)
{
    const char *kFallback = "not_eligible";
    std::vector<unsigned> raws;
    for (unsigned r = 0; r <= 63u; ++r)
        raws.push_back(r);
    raws.push_back(0x100u);
    raws.push_back(0xFFFFFFFFu);

    bool ok = true;
    int refuse_count = 0;
    for (unsigned raw : raws)
    {
        const bool refuse = (ngx_gate::decide(0, 1, raw) == ngx_gate::Decision::Refuse);
        const char *reason = ngx_gate::refusal_reason(raw);
        if (reason == nullptr)
        {
            c.bad("T-0", "refusal_reason 返回 nullptr（调用点会无条件送 %hs，那是未定义行为）");
            ok = false;
            continue;
        }
        if (refuse)
            ++refuse_count;
        const bool reason_says_refuse = (std::strcmp(reason, kFallback) != 0);
        if (refuse != reason_says_refuse)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "raw=0x%X 判定=%s 但原因串=\"%s\"（两侧不同集）", raw,
                          refuse ? "Refuse" : "Proceed", reason);
            c.bad("T-0", buf);
            ok = false;
        }
    }
    {
        // 「66 个」的口径：{0..63} 共 64 个 + 0x100 + 0xFFFFFFFF 共 2 个 = 66。
        //   ★ 写规格时记的是「64+4」（多算了 16 与 32，它们已经在 0..63 里），去重后就是 66 —— 两者
        //   不是矛盾，是同一取值域的不同记法；这里打印去重后的实际个数，避免读者以为少跑了 2 个。
        char buf[288];
        std::snprintf(buf, sizeof(buf),
                      "[T-0] raw 取值 %zu 个（0..63 加 0x100/0xFFFFFFFF，去重后 66），判 Refuse 的 %d 个"
                      "（基线 2：仅 4 与 8）",
                      raws.size(), refuse_count);
        c.note(buf);
    }
    if (refuse_count != 2)
    {
        c.bad("T-0", "判 Refuse 的取值个数 != 2（4 与 8 之外还有位被拒，或 4 / 8 没被拒）");
        ok = false;
    }
    return ok;
}

// ===========================================================================
// 六、T-1 / T-2：厂商守卫调用点与观测宏的配对率
//
// 背景（为什么是这两条数字）：NgxParamGuard.h 的 10 个包装把「厂商虚表调用」关进 SEH，调用点侧
//   紧跟一个观测宏。漏掉观测宏 ⇒ 命中被包装吞掉、日志里没有痕迹 ⇒ 实机只表现为「画面某帧错」，
//   无任何可观测证据。历史上正是靠人肉数行数核对的。
//
// T-1（窄口径，只看包装函数本身）：
//   A = 剥注释后含 ngxguard::set_ / ngxguard::get_ / ngxguard::guarded_ 的行号集合；
//   U = A 中「下一非空行不含 NGX_VT_GUARD_LOG」的行（= 未配对）；
//   E = A 中「落在 NgxBackend.cpp 里那个转发的 set_tex 包装体内」的行 —— 按**形状**算，不写死行号：
//       向上找最近的列 0 声明行，若它形如 ^inline void set_tex\( 就算 E。该包装体内是
//       ngxguard::set_tex(...) + 日志在调用点侧，故它**必然**是唯一合法未配对点。
//   判据：先断言每一行最多 1 处窄模式（否则「行数」不再等于「调用点数」，配对率无意义）；
//        |A| >= 34（当前 34）；U == E（合法未配对点恰好是它）；|A| - |U| >= 33（当前 33）。
//   ★ 34 的口径：剥注释后的行数，已剔除 4 行纯注释提及（未剥注释时是 38 行）。
//     复算：grep 未剥注释的三个前缀得 38 行；再剔除 4 行纯注释 = 34（2026-12-20 批量写入去 12 增 1）。
//
// T-2（宽口径，含转发包装与全部调用点）：
//   B = 剥注释后含 NGX_VT_GUARD_LOG 的行，排除宏定义行 ⇒ >= 37（当前 37）；
//   C = 剥注释后含 set_tex< 的行，排除 ngxguard::set_tex( 行、排除 ^inline void set_tex\( 定义行、
//       排除 #define 行 ⇒ >= 4（当前 4），且 C 的每一行都必须被「下一非空行含观测宏」配对（当前 4/4）。
//   ★ 这两条必须同时存在：只测窄口径抓不到「转发包装的调用点漏观测」，只测宽口径抓不到
//     「包装函数被整体删掉」。
// ===========================================================================
bool check_t1(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &lines = src.stripped[F_BACKEND];
    static const char *kNarrow[] = {"ngxguard::set_", "ngxguard::get_", "ngxguard::guarded_"};
    const std::regex re_set_tex_wrapper("^inline void set_tex\\(");

    bool ok = true;
    std::vector<size_t> a;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        size_t per_line = 0;
        for (const char *p : kNarrow)
            per_line += occurrences(lines[i], p);
        if (per_line > 1)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行有 %zu 处守卫包装调用（判据要求每行 <= 1，否则行数 != 调用点数）",
                          i + 1, per_line);
            c.bad("T-1", buf);
            ok = false;
        }
        if (per_line > 0)
            a.push_back(i);
    }

    std::set<size_t> unpaired;
    for (size_t i : a)
    {
        size_t nxt = 0;
        if (!next_nonblank(lines, i, nxt) || !has(lines[nxt], "NGX_VT_GUARD_LOG"))
            unpaired.insert(i);
    }

    std::set<size_t> exempt;
    for (size_t i : a)
    {
        if (!has(lines[i], "ngxguard::set_tex("))
            continue;
        size_t top = 0;
        if (enclosing_top_level_line(lines, i, top) && line_matches(trim_copy(lines[top]), re_set_tex_wrapper))
            exempt.insert(i);
    }

    const size_t paired = a.size() - unpaired.size();
    {
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "[T-1] |A|=%zu |U|(未配对)=%zu |E|(转发放行)=%zu 已配对=%zu（基线 34 / 1 / 1 / 33）",
                      a.size(), unpaired.size(), exempt.size(), paired);
        c.note(buf);
    }
    if (a.size() < 34)
    {
        c.bad("T-1", "|A| < 34：守卫包装调用点少了（基线 34 = 剥注释后行数）");
        ok = false;
    }
    if (exempt.size() != 1)
    {
        c.bad("T-1", "|E| != 1：NgxBackend.cpp 里形如 inline void set_tex(...) 的转发包装应恰好 1 个");
        ok = false;
    }
    if (unpaired != exempt)
    {
        for (size_t i : unpaired)
        {
            if (exempt.count(i))
                continue;
            char buf[384];
            size_t nxt = 0;
            const bool has_next = next_nonblank(lines, i, nxt);
            std::snprintf(buf, sizeof(buf), "第 %zu 行未配对（下一非空行=%zu，%s）: %s", i + 1,
                          has_next ? nxt + 1 : 0,
                          has_next ? "不含观测宏" : "文件末尾没有非空行", trim_copy(lines[i]).c_str());
            c.bad("T-1", buf);
        }
        for (size_t i : exempt)
        {
            if (unpaired.count(i))
                continue;
            char buf[384];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行是转发放行点却被观测宏配对了（E 按形状算出来，U 里没有它）: %s",
                          i + 1, trim_copy(lines[i]).c_str());
            c.bad("T-1", buf);
        }
        ok = false;
    }
    if (paired < 33)
    {
        c.bad("T-1", "已配对调用点 < 33（基线 33）");
        ok = false;
    }
    return ok;
}

bool check_t2(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &lines = src.stripped[F_BACKEND];
    const std::regex re_define("^#define NGX_VT_GUARD_LOG");
    const std::regex re_inline_def("^inline void set_tex\\(");

    bool ok = true;
    size_t b = 0;
    for (const std::string &l : lines)
    {
        if (!has(l, "NGX_VT_GUARD_LOG"))
            continue;
        if (line_matches(trim_copy(l), re_define))
            continue;
        ++b;
    }

    std::vector<size_t> cc;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (!has(lines[i], "set_tex<"))
            continue;
        if (has(lines[i], "ngxguard::set_tex("))
            continue;
        if (line_matches(trim_copy(lines[i]), re_inline_def))
            continue;
        if (line_matches(trim_copy(lines[i]), re_define))
            continue;
        cc.push_back(i);
    }

    size_t paired = 0;
    for (size_t i : cc)
    {
        size_t nxt = 0;
        if (next_nonblank(lines, i, nxt) && has(lines[nxt], "NGX_VT_GUARD_LOG"))
        {
            ++paired;
            continue;
        }
        char buf[384];
        std::snprintf(buf, sizeof(buf), "第 %zu 行的 set_tex 调用没有紧跟观测宏: %s", i + 1,
                      trim_copy(lines[i]).c_str());
        c.bad("T-2", buf);
        ok = false;
    }
    {
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "[T-2] |B|(观测宏行, 排除定义)=%zu |C|(set_tex 调用点)=%zu 已配对=%zu（基线 37 / 4 / 4）",
                      b, cc.size(), paired);
        c.note(buf);
    }
    if (b < 37)
    {
        c.bad("T-2", "|B| < 37：观测宏总数少了（基线 37 = 38 行含该标识符减去 1 行 #define）");
        ok = false;
    }
    if (cc.size() < 4)
    {
        c.bad("T-2", "|C| < 4：set_tex 调用点少了（基线 4）");
        ok = false;
    }
    if (paired != cc.size())
    {
        c.bad("T-2", "存在未配对的 set_tex 调用点（基线 4/4）");
        ok = false;
    }
    return ok;
}

// ===========================================================================
// 七、T-3：armed 日志行必须引用常量，不许出现字面量
//
// 背景：kGuardWrapperCount 是「包装器总数」的单一事实源。日志行若写字面量 9/10，加/减包装时日志会
//   静默对不上代码（NgxParamGuard.h 里已经明写这条纪律）。本判据把「引用常量」变成可执行断言。
// 判据：
//   a. 剥注释后含 "ngx_vt_guard armed wrappers=" 的行**恰好 1 行**（基线 1：另有两行是注释提及，
//      未剥注释时是 3 行 —— 这正是剥注释器的哨兵）；
//   b. 该行必须含 ngxguard::kGuardWrapperCount，且不含裸数字 9/10（正则 \b(9|10)\b 命中 0）；
//   c. NgxParamGuard.h 里定义行形如 "inline constexpr unsigned kGuardWrapperCount = 10;"（恰好 1 行）。
//      常量值若改，本节基线必须同改 —— 属**有意**的基线变更。
// ===========================================================================
bool check_t3(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &backend = src.stripped[F_BACKEND];
    const std::vector<std::string> &guard_h = src.stripped[F_GUARD_H];
    const std::regex re_bare_count("\\b(9|10)\\b");

    bool ok = true;
    std::vector<size_t> armed;
    for (size_t i = 0; i < backend.size(); ++i)
    {
        if (has(backend[i], "ngx_vt_guard armed wrappers="))
            armed.push_back(i);
    }
    if (armed.size() != 1)
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "剥注释后含 armed 日志的行 %zu 行（基线 1；未剥注释时是 3 行，多出来的是注释提及）",
                      armed.size());
        c.bad("T-3", buf);
        ok = false;
    }
    for (size_t i : armed)
    {
        if (!has(backend[i], "ngxguard::kGuardWrapperCount"))
        {
            char buf[384];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行没有引用 ngxguard::kGuardWrapperCount: %s", i + 1,
                          trim_copy(backend[i]).c_str());
            c.bad("T-3", buf);
            ok = false;
        }
        if (line_matches(backend[i], re_bare_count))
        {
            char buf[384];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行出现裸数字 9/10（日志里不许写字面量）: %s", i + 1,
                          trim_copy(backend[i]).c_str());
            c.bad("T-3", buf);
            ok = false;
        }
    }
    size_t def = 0;
    for (const std::string &l : guard_h)
    {
        if (trim_copy(l) == "inline constexpr unsigned kGuardWrapperCount = 10;")
            ++def;
    }
    if (def != 1)
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "NgxParamGuard.h 里 kGuardWrapperCount = 10 的定义行 %zu 行（基线 1）", def);
        c.bad("T-3", buf);
        ok = false;
    }
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "[T-3] armed 行=%zu 定义行=%zu（基线 1 / 1）", armed.size(), def);
        c.note(buf);
    }
    return ok;
}

// ===========================================================================
// 八、T-4：判定位单一来源（4 / 8 的比较只许出现在 NgxFeatureGate.h）
//
// 背景：准入判定把「raw 精确等于 4 或 8」这一事实收进 NgxFeatureGate.h，NgxBackend.cpp 只做委托。
//   一旦后端自己写 raw == 4，判据就分裂成两份：改一处不改另一处时，日志与行为会静默不一致。
// 判据 a：NgxBackend.cpp 剥注释后下列 5 类模式**逐类 0 命中**（分开计数、分开报错 ——
//   合成一个正则会让失败信息说不出是哪一类逃逸）：
//     a1 直接字面量比较            raw\s*(==|!=)\s*(4|8)u?\b
//     a2 复合赋值逃逸（raw |= 8;） raw\s*[-+*/%&|^]?=\s*(4|8)u?\b
//     a3 括号聚合逃逸（raw & (4)） raw\s*[&|]\s*\(\s*(4|8)
//     a4 拿头文件常量做比较        (==|!=|&|\|\||&&)\s*ngx_gate::k
//        ★ a4 **豁免含 static_assert( 的行**：编译期常量绑定本来就该把两个 ngx_gate 常量放在一起
//          比（唯一出现处就是 NgxBackend.cpp 里那两条 static_assert，其中一个操作数被写成
//          static_cast<unsigned>(SDK 枚举)，另一个是 ngx_gate::k*）。实测：把那两条的操作数对调，
//          未豁免时 a4 会误报（「a4 命中第 2713 行」），而那行代码完全合法。
//          ⇒ 豁免的代价：a4 不再区分 static_assert 里的常量绑定，这由 --selfcheck 第 6 节自证
//          （换序后必须仍全绿 + 运行时真违规必须仍红）兜住。
//     a5 using 引入名字            ^\s*using\s+(namespace\s+)?ngx_gate\s*(::)?
//   ★ 为什么必须有 a5：a1–a4 都要求「文本里同时出现 raw 与 4/8」。一旦有人写下
//     using ngx_gate::kAdapterUnsupported; 后面的 raw == kAdapterUnsupported 就不带前缀，
//     a1–a4 全部抓不到。a5 堵的就是这条**去掉前缀**的逃逸路径。
//
// 正对照（没有正对照的「0 命中」可能只是正则写错）：
//   pc1：同一正则 raw\s*(==|&) 在 NgxFeatureGate.h 上必须命中 —— 实测未剥注释 13 行、剥后 3 行
//        （判据：剥后 >= 2 且 未剥 > 剥后，同时证明剥注释器真的在剥，而不是「什么都没剥也刚好过」）；
//   pc2：NgxBackend.cpp 剥注释后 ngx_gate::decide( 命中**恰好 1**（基线 1）—— 证明判定确实被委托出去；
//   pc3：NgxBackend.cpp 剥注释后 ngx_gate::kAdapterUnsupported / kOsBelowMin 各**恰好 1 行**
//        （基线 1 / 1）—— 证明委托是拿头文件常量做的，不是「谁都没判」。
//
// 已知合法出现（不得误判）：后端里对 raw 的位读是取证 / 日志用（把已知位翻成 flags 名字），
//   本扫描**只禁数字字面量比较，不禁枚举名引用与位读**，否则天天假红。
//   自证负例：--selfcheck 的 N5（在文件末尾追加一个 if (raw == 4) 的函数）必须只让 T-4 变红；
//   同一变异也当「剥注释器失效」的哨兵 —— 后端里那条「不做任何位比较」的注释若没被剥掉，
//   T-4 会因为注释里的 raw == 4 变红。
// ===========================================================================
bool check_t4(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &backend = src.stripped[F_BACKEND];
    const std::vector<std::string> &gate_h = src.stripped[F_FEATUREGATE_H];

    struct Pat
    {
        const char *cls;
        const char *what;
        const char *re;
        const char *exempt; // 该行含此串则不算命中（nullptr = 不豁免）；理由见文件头 §八 的 a4 说明
    };
    static const Pat kPat[] = {
        {"a1", "直接字面量比较", "raw\\s*(==|!=)\\s*(4|8)u?\\b", nullptr},
        {"a2", "复合赋值逃逸", "raw\\s*[-+*/%&|^]?=\\s*(4|8)u?\\b", nullptr},
        {"a3", "括号聚合逃逸", "raw\\s*[&|]\\s*\\(\\s*(4|8)", nullptr},
        {"a4", "拿头文件常量做比较", "(==|!=|&|\\|\\||&&)\\s*ngx_gate::k", "static_assert("},
        {"a5", "using 引入名字（会让判定位比较去掉前缀）",
         "^\\s*using\\s+(namespace\\s+)?ngx_gate\\s*(::)?", nullptr},
    };

    bool ok = true;
    for (const Pat &p : kPat)
    {
        const std::regex re(p.re);
        size_t hits = 0;
        for (size_t i = 0; i < backend.size(); ++i)
        {
            if (p.exempt != nullptr && has(backend[i], p.exempt))
                continue;
            if (!line_matches(backend[i], re))
                continue;
            ++hits;
            char buf[384];
            std::snprintf(buf, sizeof(buf), "%s（%s）命中第 %zu 行: %s", p.cls, p.what, i + 1,
                          trim_copy(backend[i]).c_str());
            c.bad("T-4", buf);
        }
        if (hits == 0)
        {
            char buf[192];
            std::snprintf(buf, sizeof(buf), "[T-4] %s（%s）0 命中", p.cls, p.what);
            c.note(buf);
        }
        else
        {
            ok = false;
        }
    }

    // 正对照 pc1：同一正则在 NgxFeatureGate.h 上必须命中。
    const std::regex re_pc("raw\\s*(==|&)");
    size_t pc_raw = 0;
    size_t pc_stripped = 0;
    for (const std::string &l : src.raw[F_FEATUREGATE_H])
    {
        if (line_matches(l, re_pc))
            ++pc_raw;
    }
    for (const std::string &l : gate_h)
    {
        if (line_matches(l, re_pc))
            ++pc_stripped;
    }
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "[T-4] pc1 NgxFeatureGate.h 命中: 未剥注释 %zu 行 / 剥后 %zu 行（基线 13 / 3）",
                      pc_raw, pc_stripped);
        c.note(buf);
    }
    if (pc_stripped < 2 || pc_raw <= pc_stripped)
    {
        c.bad("T-4", "pc1 失败：剥后命中 < 2 或 未剥 <= 剥后 ⇒ 正则或剥注释器有一边是坏的");
        ok = false;
    }

    // 正对照 pc2：判定委托确实存在。
    const std::regex re_decide("ngx_gate::decide\\(");
    size_t pc_decide = 0;
    for (const std::string &l : backend)
    {
        if (line_matches(l, re_decide))
            ++pc_decide;
    }
    if (pc_decide != 1)
    {
        char buf[192];
        std::snprintf(buf, sizeof(buf), "pc2 失败：ngx_gate::decide( 命中 %zu 行（基线 1）", pc_decide);
        c.bad("T-4", buf);
        ok = false;
    }
    c.note("[T-4] pc2 ngx_gate::decide( 命中 " + std::to_string(pc_decide) + " 行（基线 1）");

    // 正对照 pc3：委托的实参是两个头文件常量，各恰好 1 行。
    const char *kConsts[] = {"ngx_gate::kAdapterUnsupported", "ngx_gate::kOsBelowMin"};
    for (const char *k : kConsts)
    {
        size_t hits = 0;
        for (const std::string &l : backend)
        {
            if (has(l, k))
                ++hits;
        }
        if (hits != 1)
        {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "pc3 失败：%s 命中 %zu 行（基线 1）", k, hits);
            c.bad("T-4", buf);
            ok = false;
        }
        c.note(std::string("[T-4] pc3 ") + k + " 命中 " + std::to_string(hits) + " 行（基线 1）");
    }
    return ok;
}

// ===========================================================================
// 九、T-5：same_feature_input_key 的唯一实现与全限定调用
//
// 背景：这个函数是「要不要重试一次 CreateFeature」的唯一判据，注释里还记着一次真实的 ADL 二义
//   （C2668）经过 —— 任何同名包装或 using 引入都会让「唯一实现」这个性质消失。
// 输入：恰好 3 个文件（NgxParamMap.h / NgxParamMap.cpp / NgxBackend.cpp）。
//   **不含** NgxParamMapTest.cpp：那个文件有 20 处引用，且它的职责是「用」这个函数，
//   算进来会让「唯一实现」恒真。
// 判据：
//   a. 三文件剥注释后该标识符**出现总数 == 3**（基线 3：声明 + 定义 + 调用各 1）；
//   b. 定义形态恰好 1 处，且在 NgxParamMap.cpp；其余文件 0 处。
//      ★ 「定义形态」= 行首 ^bool same_feature_input_key\( **且行尾不是分号**。不能只用行首正则：
//        NgxParamMap.h:307 有一条同样起头的**声明**（行尾 );），只用行首正则会把声明也算成定义
//        ⇒ 未变异基线上就是 1 处定义 + 1 处「其余」，T-5 必红（实测过）。
//        反过来，声明本身是**好事**：它是「定义只在本层」的对外承诺，故单独计数并要求恰好 1 处。
//   c. NgxBackend.cpp 内**非** ngx_param_map:: 限定的出现 == 0。
//      ★ 实现手段必须手写前缀判断，**不能用 lookbehind**：std::regex 的 ECMAScript 语法不支持
//        (?<!...)（std::regex_error 或静默不匹配，取决于实现）。也不要用 \b / [^:] 模拟负向断言：
//        same_feature_input_key 前面可能是 ( ! 空格 && ，[^:] 会把这些都吃掉一半，
//        判定结果依赖具体上下文 ⇒ 手写前 15 字符的尾部比较是唯一只有一种解释的写法。
//   d. 三文件 using namespace ngx_param_map 与 using ngx_param_map:: 均 == 0（基线 0 / 0）。
//      理由同 T-4 的 a5：任何 using 引入都会让判据 c 的「必须带前缀」失效。
// 自证负例：--selfcheck 的 N5（去掉调用点的 ngx_param_map:: 前缀）与 N6（在 .cpp 里再定义一份同名
//   函数）必须只让 T-5 变红。
// ===========================================================================
void for_each_occurrence(const std::string &s, const char *needle, const std::function<void(size_t)> &fn)
{
    const size_t n = std::strlen(needle);
    size_t pos = 0;
    while ((pos = s.find(needle, pos)) != std::string::npos)
    {
        fn(pos);
        pos += n;
    }
}

bool check_t5(const Sources &src, Ctx &c)
{
    static const int kScope[] = {F_PARAMMAP_H, F_PARAMMAP_CPP, F_BACKEND};
    const char *kName = "same_feature_input_key";
    const char *kQual = "ngx_param_map::";
    const size_t kQualLen = 15;

    bool ok = true;
    size_t total = 0;
    for (int f : kScope)
    {
        for (const std::string &l : src.stripped[f])
            total += occurrences(l, kName);
    }
    if (total != 3)
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "三文件出现总数 %zu（基线 3：声明 + 定义 + 调用各 1）", total);
        c.bad("T-5", buf);
        ok = false;
    }

    const std::regex re_def("^bool same_feature_input_key\\(");
    size_t def_in_cpp = 0;
    size_t def_elsewhere = 0;
    size_t decl_in_h = 0;
    for (int f : kScope)
    {
        for (const std::string &l : src.stripped[f])
        {
            if (!line_matches(l, re_def))
                continue;
            const std::string t = trim_copy(l);
            const bool is_decl = (!t.empty() && t.back() == ';');
            if (is_decl)
            {
                if (f == F_PARAMMAP_H)
                    ++decl_in_h;
                else
                    ++def_elsewhere; // 别处出现「带分号的同名形态」也是异常
                continue;
            }
            if (f == F_PARAMMAP_CPP)
                ++def_in_cpp;
            else
                ++def_elsewhere;
        }
    }
    if (def_in_cpp != 1 || def_elsewhere != 0)
    {
        char buf[288];
        std::snprintf(buf, sizeof(buf),
                      "定义形态命中: NgxParamMap.cpp %zu 处 / 其余 %zu 处（基线 1 / 0）", def_in_cpp,
                      def_elsewhere);
        c.bad("T-5", buf);
        ok = false;
    }
    if (decl_in_h != 1)
    {
        char buf[224];
        std::snprintf(buf, sizeof(buf), "NgxParamMap.h 里的声明形态 %zu 处（基线 1）", decl_in_h);
        c.bad("T-5", buf);
        ok = false;
    }

    size_t unqualified = 0;
    for (size_t i = 0; i < src.stripped[F_BACKEND].size(); ++i)
    {
        const std::string &l = src.stripped[F_BACKEND][i];
        for_each_occurrence(l, kName, [&](size_t pos) {
            const bool qualified = (pos >= kQualLen && l.compare(pos - kQualLen, kQualLen, kQual) == 0);
            if (!qualified)
            {
                ++unqualified;
                ok = false; // ★ 必须在这里就把判据置红：只累计计数不置红，N5 变异会「全绿」（实测踩过）
                char buf[384];
                std::snprintf(buf, sizeof(buf),
                              "NgxBackend.cpp 第 %zu 行的调用没带 ngx_param_map:: 前缀: %s", i + 1,
                              trim_copy(l).c_str());
                c.bad("T-5", buf);
            }
        });
    }

    if (unqualified != 0)
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "NgxBackend.cpp 里非全限定的出现 %zu 处（基线 0）", unqualified);
        c.bad("T-5", buf);
        ok = false;
    }

    size_t using_ns = 0;
    size_t using_name = 0;
    for (int f : kScope)
    {
        for (const std::string &l : src.stripped[f])
        {
            using_ns += occurrences(l, "using namespace ngx_param_map");
            using_name += occurrences(l, "using ngx_param_map::");
        }
    }
    if (using_ns != 0 || using_name != 0)
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "三文件 using 引入: namespace %zu 处 / 具名 %zu 处（基线 0 / 0）", using_ns,
                      using_name);
        c.bad("T-5", buf);
        ok = false;
    }
    {
        char buf[288];
        std::snprintf(buf, sizeof(buf),
                      "[T-5] 出现总数=%zu 定义=%zu 非限定=%zu using=%zu/%zu（基线 3 / 1 / 0 / 0 / 0）",
                      total, def_in_cpp, unqualified, using_ns, using_name);
        c.note(buf);
    }
    return ok;
}

// ===========================================================================
// 十、T-6：CreateFeatureInputKey 的六个字段集必须相等
//
// 背景：这个结构体是「自愈重试」判据的比较对象。少一个字段 ⇒ 该重试的没重试（自愈失效）；
//   多认一个每帧变的量 ⇒ 每帧重试（卡顿）。两种失效都不崩、不报错、编译零告警。
//   NgxParamMapTest 已经逐字段扰动过**当前**这 10 个字段，但它无法发现「结构体加了字段、比较链和
//   扰动表没跟」—— 那正是本判据要抓的形态。
// 六个集合：「key 加了字段」这六处必须一起跟（F4/F5/F6 是 2026-12-05 补的，理由见下）：
//   F1 = NgxParamMap.h 里 struct CreateFeatureInputKey 体内的字段名（正则见下，不枚举具体类型）；
//   F2 = NgxParamMap.cpp 里 same_feature_input_key 函数体内 a.<字段> 的集合；
//   F3 = NgxParamMapTest.cpp 里 test_same_feature_input_key 函数体内 k.<字段> 与 k2.<字段> 的并集
//        （扰动表；k2 分支单独存在，故选并集而不是只看 k）；
//   F4 = NgxBackend.cpp 的 make_feature_input_key_from 体内 k.<字段> 赋值的集合（填值点）；
//   F5 = 同文件 record_feature_create_failure 体内 key.<字段> 的集合（key_fail 日志实参表）；
//   F6 = 同文件全文件的 now_key.<字段> 的集合（key_retry 日志实参表；now_key 是局部量）。
// 判据：六者两两相等，且 |F1| == … == |F6| == kKeyFieldCount（基线 10 = 结构体字段数，见下方常量）。
// 正对照：每个集合都 >= 3（若作用域没找到、集合为空，等于「什么都没比」，必须当失败而不是通过）。
//
// 为什么要 F4/F5/F6（2026-12-05）：原判据只钉前三处，于是「给 key 加了字段、三处都跟上了，但填值点
//   忘了赋值」这一形态全绿 —— 该字段恒为默认值 ⇒ key 判「相同」⇒ 该重试的自愈被静默跳过，
//   编译零告警、T-6 与 T-16 也全绿。key_fail / key_retry 两条日志的实参表同样是手抄的 10 个字段
//   （源码注释明确要求「key 加了字段日志必须跟」），此前同样没有任何判据。
// ★ F4 的边界（不得夸大）：它只证明「每个字段都被赋值过」，不证明**来源对** —— 把 k.render_w
//   改成常量 0，F4 不变、仍然绿。所以除集合相等外另钉两条来源锚（历史上真出过错的 perf_quality
//   与 is_hdr，见下方正文）；其余 8 个字段的来源不钉，属已知边界。
// ★ 另一个已知边界：F4 是**集合**，同一字段在填值点里被赋值两次不会红（集合去重）。要钉「恰好一次」
//   得另计出现次数，代价与收益不成比例（重复赋值时最后一行生效，语义上仍是「被赋值」），本次不做。
// 自证负例：--selfcheck 的 N7（结构体加一个 bool zc = false; 字段）与 N13（加一个
//   std::uint64_t zc_probe = 0; 字段，其类型不在早期白名单里）都必须只让 T-6 变红；
//   N42（填值点把 k.is_hdr 改名成结构体里没有的 k.is_hdrr，行数不变）同样只红 T-6 —— 它证明
//   F4 咬得住「填值点与结构体不一致」这一形态（F4 少一个成员正是「加字段忘填」的等价形态）。
//   ★ N13 存在的唯一理由：早期版本把类型写成封闭白名单
//     (?:std::uint32_t|int|unsigned int|bool)，于是 std::uint64_t / unsigned / std::size_t / float
//     这些类型的字段**一个都抓不到** —— 结构体加了字段、比较链和扰动表没跟，T-6 仍然全绿。
//     实测复现：往结构体里加 std::uint64_t zc_probe = 0;（比较链不动）⇒ 三个集合都仍是 10、
//     T-6 PASS。现在类型部分改成不封闭形态（见 re_field），即「一个或多个标识符 token + 字段名
//     + 等号」。作用域已限定在 struct 定义行到结束的"};"之间，放宽后不会误收文件其它位置
//     （|F1| 实测仍为 10）。
//   ★ 残余局限（不封闭 ≠ 全形态）：带模板实参的字段仍抓不到，例如 std::array<int, 4> arr {};
//     （token 里有 < , >，正则要求 token 只由 [A-Za-z0-9_:] 组成）；函数指针字段、位域
//     （bool flag : 1; 没有等号）同理。要覆盖它们得做真正的声明解析，代价与收益不成比例 ——
//     这两个形态在本结构体里不出现，且一旦有人给比较链补字段，F2/F3 仍会因「多一个字段」变红。
// ===========================================================================

// ---- 共用件 1：key 字段数基线（T-6 与 T-16 共用）----
// 为什么是硬编码而不是派生：结构体字段数没有可暴露的接口（§五.2 只要求**能**由接口暴露的常量
//   不许抄第二份）；与 kCheckCount 同一种风格 —— 有意让「加字段」必须在这里被看见一次。
constexpr size_t kKeyFieldCount = 10;

// ---- 共用件 2：F1 解析（T-6 与 T-16 共用）----
// 从 NgxParamMap.h 的 struct CreateFeatureInputKey 体里收集字段名。
// 为什么抽成 helper：T-16 也要读同一份 F1；两份解析器各自演化必然各漏一半（§五.2）。
//   id 只用于失败消息：两处调用方的消息文本逐字相同，只有判据编号不同。
// 为什么不用 block_span()：block_span 要求 `lines[j][0] == '}'` **且** `trim_copy(lines[j]) == "}"`；
//   NgxParamMap.h 唯一的列 0 `}` 是 `} // namespace ngx_param_map`（带尾注释，trim 后不等于 "}"），
//   而结构体本身以 `};` 收尾 ⇒ block_span 认不出任何候选、会一直找到文件末尾。
//   所以本结构体不能走 block_span()，必须用「找定义行 + 向下扫描 trim_copy == "};"」的方式。
// ★ 类型部分必须用**非捕获组** (?:...)：若写成 (std::uint32_t|int|...) 捕获组 1 就是类型名，
//   字段名会落在捕获组 2 上，于是 F1 变成 {bool,int,std::uint32_t,unsigned int} 四个类型名 ——
//   实测就是这个错（|F1|=4 而字段有 10 个），且它表现为「F1 与 F2 完全不同集」而不是崩溃。
// ★ 类型部分**不许是封闭白名单**：写成 (?:std::uint32_t|int|unsigned int|bool) 时，
//   std::uint64_t / unsigned / std::size_t / float 的字段一个都抓不到 ⇒ 结构体加字段、比较链
//   没跟，T-6 仍然全绿（实测：加 std::uint64_t zc_probe = 0; 后 |F1|=|F2|=|F3|=10、T-6 PASS）。
//   现在的写法 =「一个或多个标识符 token（允许带 ::）+ 字段名 + 等号」，不枚举具体类型。
bool extract_key_fields(const std::vector<std::string> &h, std::set<std::string> &f1, const char *id,
                        Ctx &c)
{
    const std::regex re_struct("^struct CreateFeatureInputKey");
    const std::regex re_field("^\\s*[A-Za-z_][\\w:]*(?:\\s+[A-Za-z_][\\w:]*)*\\s+(\\w+)\\s*=");
    size_t st = 0;
    bool found = false;
    for (size_t i = 0; i < h.size(); ++i)
    {
        if (line_matches(trim_copy(h[i]), re_struct))
        {
            st = i;
            found = true;
            break;
        }
    }
    if (!found)
    {
        c.bad(id, "NgxParamMap.h 里找不到 struct CreateFeatureInputKey 的定义行");
        return false;
    }
    size_t end = 0;
    bool closed = false;
    for (size_t j = st + 1; j < h.size(); ++j)
    {
        if (trim_copy(h[j]) == "};")
        {
            end = j;
            closed = true;
            break;
        }
    }
    if (!closed)
    {
        c.bad(id, "struct CreateFeatureInputKey 没有找到结束的 };");
        return false;
    }
    for (size_t i = st + 1; i < end; ++i)
        collect_group1(h[i], re_field, f1);
    return true;
}

bool check_t6(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &h = src.stripped[F_PARAMMAP_H];
    const std::vector<std::string> &cpp = src.stripped[F_PARAMMAP_CPP];
    const std::vector<std::string> &test = src.stripped[F_PARAMMAP_TEST];

    const std::regex re_use_a("a\\.(\\w+)");
    const std::regex re_use_k("k\\.(\\w+)\\s*=");
    const std::regex re_use_k2("k2\\.(\\w+)\\s*=");
    const std::regex re_func("^bool same_feature_input_key\\(");
    const std::regex re_test("^(?:static\\s+)?void\\s+test_same_feature_input_key\\s*\\(");

    // F4/F5/F6 的锚点与正则（2026-12-05）。F4/F5 走「定义行 + block_span」，F6 走全文件口径：
    //   block_span 要求结束行是**列 0 且 trim 后恰好是 "}"** 的行 —— 实测这两个函数都是这种收尾，
    //   函数体内没有列 0 的内层花括号 ⇒ 不会提前截断。
    const std::regex re_def_fill("^static CreateFeatureInputKey make_feature_input_key_from\\(");
    const std::regex re_use_fill("k\\.(\\w+)\\s*=(?!=)");
    const std::regex re_def_fail("^static void record_feature_create_failure\\(");
    const std::regex re_use_key("\\bkey\\.(\\w+)");
    const std::regex re_use_now("now_key\\.(\\w+)");
    // F4 的 span 内原文：来源锚只在 span 内查（见本函数末尾）。
    std::string fill_text;

    bool ok = true;
    std::set<std::string> f1;
    std::set<std::string> f2;
    std::set<std::string> f3;
    std::set<std::string> f4;
    std::set<std::string> f5;
    std::set<std::string> f6;

    // F1（结构体字段集）的解析与正则都抽在 extract_key_fields 里，与 T-16 共用；
    //   失败消息文本与旧版逐字相同（只有判据编号不同），T-6 的判定语义不变。
    if (!extract_key_fields(h, f1, "T-6", c))
        ok = false;

    size_t fn = 0;
    bool fn_found = false;
    for (size_t i = 0; i < cpp.size(); ++i)
    {
        if (line_matches(cpp[i], re_func))
        {
            fn = i;
            fn_found = true;
            break;
        }
    }
    if (!fn_found)
    {
        c.bad("T-6", "NgxParamMap.cpp 里找不到 bool same_feature_input_key( 的定义行");
        ok = false;
    }
    else
    {
        Span span;
        if (!block_span(cpp, fn, span))
        {
            c.bad("T-6", "same_feature_input_key 的函数体没有找到结束的右花括号");
            ok = false;
        }
        else
        {
            for (size_t i = span.begin; i <= span.end; ++i)
                collect_group1(cpp[i], re_use_a, f2);
        }
    }

    size_t tf = 0;
    bool tf_found = false;
    for (size_t i = 0; i < test.size(); ++i)
    {
        if (line_matches(test[i], re_test))
        {
            tf = i;
            tf_found = true;
            break;
        }
    }
    if (!tf_found)
    {
        c.bad("T-6", "NgxParamMapTest.cpp 里找不到 void test_same_feature_input_key( 的定义行");
        ok = false;
    }
    else
    {
        Span span;
        if (!block_span(test, tf, span))
        {
            c.bad("T-6", "test_same_feature_input_key 的函数体没有找到结束的右花括号");
            ok = false;
        }
        else
        {
            for (size_t i = span.begin; i <= span.end; ++i)
            {
                collect_group1(test[i], re_use_k, f3);
                collect_group1(test[i], re_use_k2, f3);
            }
        }
    }

    // F4（填值点）：主持「给 key 加了字段、填值点忘了赋值」这一形态。
    const std::vector<std::string> &back = src.stripped[F_BACKEND];
    {
        size_t kf = 0;
        bool kf_found = false;
        for (size_t i = 0; i < back.size(); ++i)
        {
            if (line_matches(back[i], re_def_fill))
            {
                kf = i;
                kf_found = true;
                break;
            }
        }
        if (!kf_found)
        {
            c.bad("T-6", "NgxBackend.cpp 里找不到 make_feature_input_key_from( 的定义行");
            ok = false;
        }
        else
        {
            Span span;
            if (!block_span(back, kf, span))
            {
                c.bad("T-6", "make_feature_input_key_from 的函数体没有找到结束的右花括号");
                ok = false;
            }
            else
            {
                for (size_t i = span.begin; i <= span.end; ++i)
                {
                    collect_group1(back[i], re_use_fill, f4);
                    fill_text += back[i];
                    fill_text += '\n';
                }
            }
        }
    }

    // F5（key_fail 日志实参）：源码注释要求「key 加了字段日志必须跟」，此前无判据。
    //   ★ 正则必须带词边界 \b：不带时 key\.(\w+) 是子串匹配，now_key.<字段> / <xxx>_key.<字段>
    //     都会被误收 ⇒ 把某处 key.<字段> 改成 now_key.<同一字段>，|F5| 仍是 10、T-6 假绿（审核实测）。
    {
        size_t rf = 0;
        bool rf_found = false;
        for (size_t i = 0; i < back.size(); ++i)
        {
            if (line_matches(back[i], re_def_fail))
            {
                rf = i;
                rf_found = true;
                break;
            }
        }
        if (!rf_found)
        {
            c.bad("T-6", "NgxBackend.cpp 里找不到 record_feature_create_failure( 的定义行");
            ok = false;
        }
        else
        {
            Span span;
            if (!block_span(back, rf, span))
            {
                c.bad("T-6", "record_feature_create_failure 的函数体没有找到结束的右花括号");
                ok = false;
            }
            else
            {
                for (size_t i = span.begin; i <= span.end; ++i)
                    collect_group1(back[i], re_use_key, f5);
            }
        }
    }

    // F6（key_retry 日志实参）：now_key 是局部量，全文件只在这条日志里按字段访问 ⇒ 全文件口径即可
    //   （若将来别处也写 now_key.<字段>，集合仍要求 == F1，不会漏）。
    for (const std::string &line : back)
        collect_group1(line, re_use_now, f6);

    {
        char buf[320];
        std::snprintf(buf, sizeof(buf),
                      "[T-6] |F1|=%zu |F2|=%zu |F3|=%zu |F4|=%zu |F5|=%zu |F6|=%zu"
                      "（基线 %zu / %zu / %zu / %zu / %zu / %zu）",
                      f1.size(), f2.size(), f3.size(), f4.size(), f5.size(), f6.size(), kKeyFieldCount,
                      kKeyFieldCount, kKeyFieldCount, kKeyFieldCount, kKeyFieldCount, kKeyFieldCount);
        c.note(buf);
    }
    if (f1.size() < 3)
    {
        c.bad("T-6", "F1 少于 3 个字段 ⇒ 作用域没找到或结构体被清空（正对照失败）");
        ok = false;
    }
    if (f2.size() < 3)
    {
        c.bad("T-6", "F2 少于 3 个字段 ⇒ same_feature_input_key 的作用域没找到（正对照失败）");
        ok = false;
    }
    if (f3.size() < 3)
    {
        c.bad("T-6", "F3 少于 3 个字段 ⇒ 单测扰动表的作用域没找到（正对照失败）");
        ok = false;
    }
    if (f4.size() < 3)
    {
        c.bad("T-6", "F4 少于 3 个字段 ⇒ 填值点的作用域没找到（正对照失败）");
        ok = false;
    }
    if (f5.size() < 3)
    {
        c.bad("T-6", "F5 少于 3 个字段 ⇒ key_fail 日志的作用域没找到（正对照失败）");
        ok = false;
    }
    if (f6.size() < 3)
    {
        c.bad("T-6", "F6 少于 3 个字段 ⇒ key_retry 日志的字段访问没找到（正对照失败）");
        ok = false;
    }

    auto report_diff = [&](const char *id, const std::set<std::string> &a, const char *aname,
                           const std::set<std::string> &b, const char *bname) {
        for (const std::string &s : a)
        {
            if (!b.count(s))
            {
                c.bad(id, std::string(aname) + " 有而 " + bname + " 没有: " + s);
                ok = false;
            }
        }
    };
    report_diff("T-6", f1, "F1(结构体)", f2, "F2(比较链)");
    report_diff("T-6", f2, "F2(比较链)", f1, "F1(结构体)");
    report_diff("T-6", f1, "F1(结构体)", f3, "F3(单测扰动)");
    report_diff("T-6", f3, "F3(单测扰动)", f1, "F1(结构体)");
    report_diff("T-6", f1, "F1(结构体)", f4, "F4(填值点)");
    report_diff("T-6", f4, "F4(填值点)", f1, "F1(结构体)");
    report_diff("T-6", f1, "F1(结构体)", f5, "F5(key_fail 日志)");
    report_diff("T-6", f5, "F5(key_fail 日志)", f1, "F1(结构体)");
    report_diff("T-6", f1, "F1(结构体)", f6, "F6(key_retry 日志)");
    report_diff("T-6", f6, "F6(key_retry 日志)", f1, "F1(结构体)");
    if (f1.size() != f2.size() || f1.size() != f3.size() || f1.size() != f4.size() ||
        f1.size() != f5.size() || f1.size() != f6.size() || f1.size() != kKeyFieldCount)
    {
        c.bad("T-6", "六个字段集不只两两相等，或大小 != " + std::to_string(kKeyFieldCount) +
                          "（基线 " + std::to_string(kKeyFieldCount) + "）");
        ok = false;
    }
    // 来源锚（2026-12-05）：F4 只保证「被赋值过」，不保证来源对。这两处是历史上真出过错的地方 ——
    //   perf_quality 曾用 perf_quality_for_create(quality_from_ratio(...))，key 里记的 pq 因此不是实际
    //   写进参数袋的那个；is_hdr 曾取 g_hdr（死状态），于是永远判不出 HDR 变化。各钉一条正则。
    //   ★ 正则必须**绑定字段名**（k.<字段> = <来源>），不能只查来源子串：只查来源时把
    //     k.perf_quality 与 k.render_preset 的右值互换，两条锚都仍命中 ⇒ 假绿（审核实测）。
    //   ★ 仍然只在 fill_text（= F4 的 span 拼接）里查：这两个来源在全文件里都不唯一（实测
    //     "= resolve_create_quality(" 3 处、"= ev.is_hdr;" 2 处）⇒ 全文件查会假绿。
    const std::regex re_pq_src("k\\.perf_quality\\s*=\\s*resolve_create_quality\\(");
    const std::regex re_hdr_src("k\\.is_hdr\\s*=\\s*ev\\.is_hdr;");
    if (!std::regex_search(fill_text, re_pq_src))
    {
        c.bad("T-6", "填值点里 k.perf_quality 不再来自 resolve_create_quality"
                     "（与 create_feature 不同源 ⇒ key 记的 pq 不是实际写进去的那个）");
        ok = false;
    }
    if (!std::regex_search(fill_text, re_hdr_src))
    {
        c.bad("T-6", "填值点里 k.is_hdr 不再取 ev.is_hdr（取 g_hdr 会永远判不出 HDR 变化）");
        ok = false;
    }
    return ok;
}

// ===========================================================================
// 十一、T-7：resolve_create_quality 的唯一实现 + 三调用点同源
//
// 背景：选档结果是从三个调用点写进参数袋 / 日志 / 比较的。三处若换了位置或用不同实参，
//   就是「日志报 X、实际 Set Y」的静默错图形态（不崩、不报错）。
// 判据：
//   a. NgxBackend.cpp 未剥注释时含 resolve_create_quality( 的行 == 5，剥注释后 == 4
//      （差的 1 行是注释里的提及；基线 5 / 4），且剥后每行最多 1 处（否则行数 != 调用点数）；
//   b. 定义形态 ^(static\s+)?int\s+resolve_create_quality\( 恰好 1 行（基线 1）；
//   b2. 定义行从起始行拼到第一个右括号，连续空白压成单空格后**逐字节**比较 —— 断言形参名与顺序。
//      ★ 必须做「拼接 + 压空白 + trim」：形参列表跨 3 行且缩进不同，不压空白则未变异基线上就红。
//      基线串：
//      static int resolve_create_quality(std::uint32_t render_w, std::uint32_t render_h,
//                                        std::uint32_t display_w, std::uint32_t display_h,
//                                        bool log_decision)
//   c. 调用形态（= 剥后的行 - 定义行）恰好 3 处（基线 3），且每处实参文本必须是
//      "inst.rw, inst.rh, inst.uw, inst.uh, true" 或 "inst.rw, inst.rh, inst.uw, inst.uh, false"
//      （即 5 个实参的名字与顺序固定，只允许末位真假不同）；
//   d. 上述 3 处里 true 恰 1 处、false 恰 2 处（基线 1 / 2）。
// 自证负例：--selfcheck 的 N8（把某调用点的 uw/uh 对调）让 c 红；N12（定义侧形参对调）让 b2 红。
// ===========================================================================
bool extract_call_args(const std::string &line, std::string &args)
{
    const char *kCall = "resolve_create_quality(";
    const size_t pos = line.find(kCall);
    if (pos == std::string::npos)
        return false;
    const size_t start = pos + std::strlen(kCall);
    const size_t end = line.find(')', start);
    if (end == std::string::npos)
        return false;
    args = collapse_ws(trim_copy(line.substr(start, end - start)));
    return true;
}

bool check_t7(const Sources &src, Ctx &c)
{
    const char *kCall = "resolve_create_quality(";
    const char *kArgsTrue = "inst.rw, inst.rh, inst.uw, inst.uh, true";
    const char *kArgsFalse = "inst.rw, inst.rh, inst.uw, inst.uh, false";
    const char *kDefNorm =
        "static int resolve_create_quality(std::uint32_t render_w, std::uint32_t render_h, "
        "std::uint32_t display_w, std::uint32_t display_h, bool log_decision)";

    const std::vector<std::string> &raw = src.raw[F_BACKEND];
    const std::vector<std::string> &lines = src.stripped[F_BACKEND];
    const std::regex re_def("^(static\\s+)?int\\s+resolve_create_quality\\(");

    bool ok = true;

    size_t raw_hits = 0;
    for (const std::string &l : raw)
    {
        if (has(l, kCall))
            ++raw_hits;
    }
    std::vector<size_t> callish;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const size_t n = occurrences(lines[i], kCall);
        if (n > 1)
        {
            char buf[288];
            std::snprintf(buf, sizeof(buf), "第 %zu 行有 %zu 处调用（判据要求每行 <= 1）", i + 1, n);
            c.bad("T-7", buf);
            ok = false;
        }
        if (n > 0)
            callish.push_back(i);
    }
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "[T-7] 含调用文本的行: 未剥注释 %zu / 剥后 %zu（基线 5 / 4）",
                      raw_hits, callish.size());
        c.note(buf);
    }
    if (raw_hits != 5 || callish.size() != 4)
    {
        c.bad("T-7", "含调用文本的行数与基线不符（未剥 5 / 剥后 4）");
        ok = false;
    }

    size_t def_count = 0;
    size_t def_line = 0;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (!line_matches(lines[i], re_def))
            continue;
        ++def_count;
        def_line = i;
    }
    if (def_count != 1)
    {
        char buf[224];
        std::snprintf(buf, sizeof(buf), "定义形态命中 %zu 行（基线 1）", def_count);
        c.bad("T-7", buf);
        ok = false;
    }

    if (def_count == 1)
    {
        // b2：从定义行拼到第一个右括号，压空白后逐字节比较。
        std::string joined;
        bool closed = false;
        for (size_t i = def_line; i < lines.size() && i < def_line + 8; ++i)
        {
            joined += lines[i];
            if (lines[i].find(')') != std::string::npos)
            {
                closed = true;
                break;
            }
            joined += " ";
        }
        if (!closed)
        {
            c.bad("T-7", "定义行的形参列表在 8 行内没有闭合的右括号");
            ok = false;
        }
        else
        {
            const std::string norm = collapse_ws(trim_copy(joined));
            if (norm != kDefNorm)
            {
                c.bad("T-7", "b2 定义形态（压空白后）与基线不逐字节相同");
                c.note("  实测: " + norm);
                c.note(std::string("  基线: ") + kDefNorm);
                ok = false;
            }
            else
            {
                c.note("[T-7] b2 定义形态与基线逐字节相同");
            }
        }
    }

    size_t calls = 0;
    size_t n_true = 0;
    size_t n_false = 0;
    for (size_t i : callish)
    {
        if (def_count == 1 && i == def_line)
            continue;
        ++calls;
        std::string args;
        if (!extract_call_args(lines[i], args))
        {
            char buf[288];
            std::snprintf(buf, sizeof(buf), "第 %zu 行的实参取不到（缺右括号）", i + 1);
            c.bad("T-7", buf);
            ok = false;
            continue;
        }
        if (args == kArgsTrue)
            ++n_true;
        else if (args == kArgsFalse)
            ++n_false;
        else
        {
            char buf[448];
            std::snprintf(buf, sizeof(buf), "第 %zu 行实参文本不符（基线为 inst.rw, inst.rh, inst.uw, inst.uh, true/false）: %s",
                          i + 1, args.c_str());
            c.bad("T-7", buf);
            ok = false;
        }
    }
    {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "[T-7] 调用点=%zu true=%zu false=%zu（基线 3 / 1 / 2）", calls,
                      n_true, n_false);
        c.note(buf);
    }
    if (calls != 3)
    {
        c.bad("T-7", "调用点 != 3（基线 3）");
        ok = false;
    }
    if (n_true != 1 || n_false != 2)
    {
        c.bad("T-7", "true / false 计数 != 1 / 2（基线 1 / 2）");
        ok = false;
    }
    return ok;
}

// ===========================================================================
// 十二、T-8：20 个日志标记的集合只许不缩
//
// 背景：这些标记是实机日志的**唯一**取证入口（初始化结果 / 准入拒绝 / 实例复用与切换 / 一族释放 /
//   抖动输入 / 评估结果 / 拷贝输出 / 直通）。删一个标记 = 该事件永远可观测不到，而代码照样编译、
//   测试照样全绿 —— 只能靠本判据拦。
// 匹配口径：在**剥注释后**的行里找「L 加双引号 + 标记串」（不要求行首、串内含尾部空格时一并匹配）。
//   剥注释是必须的：这 20 个名字在注释里也有提及，不剥就会把注释当发点数。
// 判据：每个名字的命中行数 >= 基线（只许不减），基线合计 23 行。
//   ★ 基线合计 23 > 名字数 20：release_all reason= / eval ok= / motion_srv_fail 各出现 2 处，不是笔误。
// 方向标定（--selfcheck 里跑）：把任一名字的基线 +1 ⇒ 该名必须红；-1 ⇒ 必须绿。
//   这条标定证明判据方向是「只许不减」，而不是「恰好相等」（后者会让「多打一次日志」变红，
//   而那不该是失败）。
// ===========================================================================
struct LogMarker
{
    const char *name;
    int declared;
};

constexpr int kLogMarkerCount = 20;
// ★ 表声明成**不写长度**的数组，再用 static_assert 把 std::size 钉在 kLogMarkerCount 上：
//   若写成 kLogMarkers[kLogMarkerCount] 且少写一条初值，MSVC 只会把缺的那条零初始化
//   （name == nullptr）⇒ 运行到 std::string(nullptr) 直接崩，而不是编译期报错。
//   现在少写一条 = 编译不过（尺寸不匹配），多写一条同样编译不过。
const LogMarker kLogMarkers[] = {
    {"ngx_core init ok=0 ", 1},
    {"ngx_core init ok=1 ", 1},
    {"ngx_core feature_req at=preinit ", 1},
    {"ngx_core init refused at=preinit ", 1},
    {"ngx_core gate armed at=preinit ", 1},
    {"ngx_core appid=", 1},
    {"ngx_core passthrough=1 backend=ngx", 1},
    {"ngx_inst switch from=", 1},
    {"ngx_inst reuse from=", 1},
    {"ngx_inst reuse skip reason=", 1},
    {"ngx_core release_all reason=", 2},
    {"ngx_in jitter=", 1},
    {"ngx_out copy out=", 1},
    {"ngx_core eval ok=", 2},
    {"ngx_core let_go ", 1},
    // 深度输入 SRV（2026-12-03）：这两条是「深度视图为什么没建出来」的唯一入口。
    //   前者在格式不在表里时打（可能是恰好正确的保底，也可能是必定失败的错族），
    //   后者在 CreateShaderResourceView 真失败时打；两条都走各自的限频槽。
    {"ngx_core depth_srv_fmt_unmapped fmt=", 1},
    {"ngx_core depth_srv_fail fmt=", 1},
    // 2026-12-04（37a）：三条失败/锁存路径标记。健康会话一次都不触发，加入判据是为了
    //   让「删掉这三条日志」必然变红（与上面 17 条同一纪律；motion 的两个调用点 declared=2）。
    {"ngx_core create_feature retry_gate ", 1},
    {"ngx_core motion_srv_fail ", 2},
    {"ngx_core depth_srv_skip ", 1},
};

static_assert(std::size(kLogMarkers) == static_cast<size_t>(kLogMarkerCount),
              "kLogMarkerCount 与 kLogMarkers 的实际条数不一致：加/删日志标记时两处必须同时改");

using MarkerCounts = std::array<int, kLogMarkerCount>;

MarkerCounts default_marker_counts()
{
    MarkerCounts out{};
    for (int i = 0; i < kLogMarkerCount; ++i)
        out[static_cast<size_t>(i)] = kLogMarkers[i].declared;
    return out;
}

bool check_t8(const Sources &src, const MarkerCounts &declared, Ctx &c)
{
    const std::vector<std::string> &lines = src.stripped[F_BACKEND];
    bool ok = true;
    std::string summary = "[T-8]";
    int total_actual = 0;
    int total_declared = 0;
    for (int m = 0; m < kLogMarkerCount; ++m)
    {
        const std::string needle = std::string("L\"") + kLogMarkers[m].name;
        int hits = 0;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (has(lines[i], needle.c_str()))
                ++hits;
        }
        const int want = declared[static_cast<size_t>(m)];
        total_actual += hits;
        total_declared += want;
        summary += " ";
        summary += kLogMarkers[m].name;
        summary += "=" + std::to_string(hits);
        if (hits < want)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "标记 \"%s\" 命中 %d 行 < 基线 %d 行（日志可观测性退化了）",
                          kLogMarkers[m].name, hits, want);
            c.bad("T-8", buf);
            ok = false;
        }
    }
    summary += " | 合计 " + std::to_string(total_actual) + " / 基线 " + std::to_string(total_declared);
    c.note(summary);
    return ok;
}

// ===========================================================================
// 十三、T-9：provider 枚举单一来源守卫（防 NgxBackend.cpp 回退本地枚举副本）
//
// 背景：NgxBackend.cpp 直接复用 NgxProviderPick.h 的 ngx_provider_pick::Mode 与
//   ngx_provider_pick::RegistryStage，消除两侧同名枚举副本与静态强转。
// 判据（三腿 fail-closed）：
//   a. NgxBackend.cpp 剥注释后禁止再出现本地副本符号：
//      \bkProvider(Auto|Nvidia|External)\b / \bNgxProviderMode\b / \bProviderStage\b /
//      \bprovider_mode_name\b 全部必须 0 命中；
//   b. NgxBackend.cpp 剥注释后正对照：必须直接引用 `ngx_provider_pick::Mode::` 与
//      `ngx_provider_pick::RegistryStage::`（各 >= 1 次，防 using namespace 去前缀逃逸）；
//   c. NgxProviderPick.h 剥注释后权威定义 `^enum class Mode\b` 与
//      `^enum class RegistryStage\b` 各恰好命中 1 行。
// 自证负例：N9（在 NgxBackend.cpp 注入唯一声明 `enum NgxProviderMode : int { kDummy = 0 };`）
//   精确只打红 T-9；另有 run_selfcheck 第 9 节分腿测试 9a..9e 逐条验证。
// ===========================================================================
bool check_t9(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &backend = src.stripped[F_BACKEND];
    const std::vector<std::string> &pick_h = src.stripped[F_PROVIDERPICK_H];

    struct BannedPattern
    {
        const char *label;
        std::regex re;
        size_t hits = 0;
    };
    std::vector<BannedPattern> banned;
    banned.push_back({"kProvider(Auto|Nvidia|External)", std::regex("\\bkProvider(Auto|Nvidia|External)\\b")});
    banned.push_back({"NgxProviderMode", std::regex("\\bNgxProviderMode\\b")});
    banned.push_back({"ProviderStage", std::regex("\\bProviderStage\\b")});
    banned.push_back({"provider_mode_name", std::regex("\\bprovider_mode_name\\b")});

    size_t direct_mode_refs = 0;
    size_t direct_stage_refs = 0;
    for (const std::string &line : backend)
    {
        for (BannedPattern &bp : banned)
            for (std::sregex_iterator it(line.begin(), line.end(), bp.re), end; it != end; ++it)
                ++bp.hits;
        direct_mode_refs += occurrences(line, "ngx_provider_pick::Mode::");
        direct_stage_refs += occurrences(line, "ngx_provider_pick::RegistryStage::");
    }

    const std::regex re_mode_def("^enum class Mode\\b");
    const std::regex re_stage_def("^enum class RegistryStage\\b");
    size_t mode_defs = 0;
    size_t stage_defs = 0;
    for (const std::string &line : pick_h)
    {
        const std::string t = trim_copy(line);
        if (line_matches(t, re_mode_def))
            ++mode_defs;
        if (line_matches(t, re_stage_def))
            ++stage_defs;
    }

    bool ok = true;
    size_t total_banned = 0;
    for (const BannedPattern &bp : banned)
    {
        total_banned += bp.hits;
        if (bp.hits != 0)
        {
            c.bad("T-9", std::string("后端出现禁用副本符号 ") + bp.label + "（实测 " +
                             std::to_string(bp.hits) + " 处，期望 0）");
            ok = false;
        }
    }
    if (direct_mode_refs < 1)
    {
        c.bad("T-9", "后端缺少 ngx_provider_pick::Mode:: 直接引用（期望 >= 1）");
        ok = false;
    }
    if (direct_stage_refs < 1)
    {
        c.bad("T-9", "后端缺少 ngx_provider_pick::RegistryStage:: 直接引用（期望 >= 1）");
        ok = false;
    }
    if (mode_defs != 1)
    {
        c.bad("T-9", "NgxProviderPick.h 中 enum class Mode 定义命中 " + std::to_string(mode_defs) + " 行（期望 1）");
        ok = false;
    }
    if (stage_defs != 1)
    {
        c.bad("T-9", "NgxProviderPick.h 中 enum class RegistryStage 定义命中 " + std::to_string(stage_defs) +
                         " 行（期望 1）");
        ok = false;
    }

    {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "[T-9] 禁用副本=%zu(期望0) | 直接引用 Mode=%zu Stage=%zu | 权威定义 Mode=%zu Stage=%zu",
                      total_banned, direct_mode_refs, direct_stage_refs, mode_defs, stage_defs);
        c.note(buf);
    }
    return ok;
}

// ===========================================================================
// 十四、T-10 / T-11：单测的「定义 ↔ main 调用」一致性与失败返回约定
//
// T-10 背景：ctest 只跑 main。定义一个 test_xxx() 却忘了在 main 里调，测试仍然全绿 —— 这是
//   「加了用例但没生效」的典型形态，且没有任何信号。判据：四个单测文件各自
//   定义集 ^(?:static\s+)?void\s+(test_\w+)\s*\( 与 main 内的调用集 ^\s*(test_\w+)\(\); 必须相等，
//   且大小 == 14 / 8 / 6 / 6（基线：NgxParamMapTest / NgxProviderPickTest / NgxFeatureGateTest /
//   NgxDepthSrvFmtTest）。
// T-11 背景：四个单测都用「main 返回 g_failures == 0 ? 0 : 1」把失败传给 ctest。
//   一旦有人改成 return 0，所有断言变哑（ctest 永远绿）。判据：每个文件剥注释后该语句恰好 1 次。
// ===========================================================================
bool check_t10(const Sources &src, Ctx &c)
{
    static const int kScope[] = {F_PARAMMAP_TEST, F_PROVIDERPICK_TEST, F_FEATUREGATE_TEST, F_DEPTHSRVFMT_TEST};
    static const int kBaseline[] = {14, 8, 6, 6};
    const int scope_n = static_cast<int>(sizeof(kScope) / sizeof(kScope[0]));
    const int base_n  = static_cast<int>(sizeof(kBaseline) / sizeof(kBaseline[0]));
    const std::regex re_def("^(?:static\\s+)?void\\s+(test_\\w+)\\s*\\(");
    const std::regex re_call("^\\s*(test_\\w+)\\(\\);");

    if (scope_n != base_n)
    {
        c.bad("T-10", "kScope 与 kBaseline 长度不一致（漏改一处 ⇒ 尾部文件静默不检查）");
        return false;
    }

    bool ok = true;
    for (int idx = 0; idx < scope_n; ++idx)
    {
        const int f = kScope[idx];
        std::set<std::string> defs;
        std::set<std::string> calls;
        for (const std::string &l : src.stripped[f])
        {
            std::smatch m;
            if (std::regex_search(l, m, re_def))
                defs.insert(m[1].str());
            else if (std::regex_search(l, m, re_call))
                calls.insert(m[1].str());
        }
        char buf[256];
        std::snprintf(buf, sizeof(buf), "[T-10] %s 定义=%zu 调用=%zu（基线 %d / %d）", kFiles[f].rel,
                      defs.size(), calls.size(), kBaseline[idx], kBaseline[idx]);
        c.note(buf);
        if (static_cast<int>(defs.size()) != kBaseline[idx] ||
            static_cast<int>(calls.size()) != kBaseline[idx])
        {
            c.bad("T-10", std::string(kFiles[f].rel) + " 的定义数或调用数与基线不符");
            ok = false;
        }
        for (const std::string &s : defs)
        {
            if (!calls.count(s))
            {
                c.bad("T-10", std::string(kFiles[f].rel) + " 定义了但 main 没调用: " + s);
                ok = false;
            }
        }
        for (const std::string &s : calls)
        {
            if (!defs.count(s))
            {
                c.bad("T-10", std::string(kFiles[f].rel) + " main 调用了但不存在的用例: " + s);
                ok = false;
            }
        }
    }
    return ok;
}

bool check_t11(const Sources &src, Ctx &c)
{
    static const int kScope[] = {F_PARAMMAP_TEST, F_PROVIDERPICK_TEST, F_FEATUREGATE_TEST, F_DEPTHSRVFMT_TEST};
    const char *kRet = "return g_failures == 0 ? 0 : 1;";
    bool ok = true;
    for (int f : kScope)
    {
        size_t hits = 0;
        for (const std::string &l : src.stripped[f])
            hits += occurrences(l, kRet);
        if (hits != 1)
        {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "%s 里失败返回语句出现 %zu 次（基线 1；改成 return 0 会让断言全哑）",
                          kFiles[f].rel, hits);
            c.bad("T-11", buf);
            ok = false;
        }
        c.note(std::string("[T-11] ") + kFiles[f].rel + " 失败返回语句 " + std::to_string(hits) + " 次（基线 1）");
    }
    return ok;
}

// ===========================================================================
// 十五、T-12：release_all 的两处发射点必须是「exchange(true) 收值 + if (!<变量>)」形状
//
// 背景（本判据存在的**唯一**理由）：NgxBackend.cpp 有 9 个 g_release_all 置位点，其中只有 2 处伴发
//   `ngx_core release_all reason=` 日志行（shader_failure 一处、eval_fail_streak==3 一处）。这两处靠
//   `exchange(true)` 的**返回值**判断是不是「首次 0→1」，只在首次才打日志（每处每进程至多 1 行）。
//   若把 exchange 换成 store(true)：拿不到旧值 ⇒「首次」这个事实消失 ⇒ 该路径每走一次就打一行，
//   同一处日志从 1 行变成 N 行。
//   ★ 而 T-8 只禁止「日志标记变少」（只许不减）——**日志变多它不管** ⇒ 这类退化此前没有任何判据会红。
//   本判据就是补这个洞；--selfcheck 的 N14 复现「发射点退化成 store」，第 7 节复现「丢了 if 条件」。
//
// 判据（剥注释后按行扫 NgxBackend.cpp）：
//   a. `g_release_all.exchange(true` 守卫行**恰好 2 行**：少一行 ⇒ 有发射点退化成了 store/load；
//      多一行 ⇒ 多出未登记的发射点。多与少都是缺陷 ⇒ 这里用**精确相等**，不用 T-1/T-2 的「≥ 下界」
//      （那两条钉的是配对率，多一对「调用 + 观测」是正常新增；T-12 钉的是「这两处**就是**这个形状」）。
//   b. 每个守卫行都要把 exchange 的返回值收进具名 bool 变量（否则 c 的 `if (!<变量>)` 无从成立）。
//   c. 每个守卫行之后 kEmitWindow 行内必须有 release_all 日志行，且**两者之间**有一条
//      `if (!<变量>)`（变量名取自 b）—— 少了它，日志就从「首次一行」退化成「每次都打」。
//   d. 每一行 release_all 日志都必须被某个守卫行认领（否则就是「无守卫的发射点」）。
//   e. `g_release_all.store(` 行之后 kEmitWindow 行内**不许**出现该日志行（拿 store 当发射点 ⇒ 日志重复）。
//
// fail-closed：守卫行数不符 / 日志行认领不到 / 区间内找不到 if 或日志 ⇒ 全部红；绝不「0 命中 ⇒ 通过」。
//   正则若写坏了，两条计数（2 / 2）会先红 ⇒ 判据自身坏掉时宁可假红，不会假绿。
// ===========================================================================
constexpr size_t kEmitWindow = 6;

bool check_t12(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &lines = src.stripped[F_BACKEND];
    const std::regex re_exchange("g_release_all\\s*\\.\\s*exchange\\s*\\(\\s*true\\b");
    // 收值形态：`[const] bool <var> = g_release_all.exchange(true`。变量名留作 c 的 if 判据。
    const std::regex re_capture(
        "\\bbool\\s+([A-Za-z_]\\w*)\\s*=\\s*g_release_all\\s*\\.\\s*exchange\\s*\\(\\s*true\\b");
    const std::regex re_store("g_release_all\\s*\\.\\s*store\\s*\\(");
    const char *kLogNeedle = "L\"ngx_core release_all reason=";

    std::vector<size_t> guards;
    std::vector<size_t> logs;
    std::vector<size_t> stores;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (std::regex_search(lines[i], re_exchange))
            guards.push_back(i);
        if (has(lines[i], kLogNeedle))
            logs.push_back(i);
        if (std::regex_search(lines[i], re_store))
            stores.push_back(i);
    }

    bool ok = true;
    // a. 守卫行恰好 2 行（基线：shader_failure 与 eval_fail_streak==3 各一处）。
    if (guards.size() != 2)
    {
        char buf[384];
        std::snprintf(buf, sizeof(buf),
                      "g_release_all.exchange(true 守卫行实测 %zu 行（基线 2：两处 release_all 发射点）。"
                      "少一行 ⇒ 有发射点退化成了 store/load（日志会重复或丢失）；多一行 ⇒ 多出未登记的发射点",
                      guards.size());
        c.bad("T-12", buf);
        ok = false;
    }
    // b. release_all 日志也恰好 2 行（T-8 只要求 >= 2；这里把「两处各一行」钉成精确值）。
    if (logs.size() != 2)
    {
        char buf[288];
        std::snprintf(buf, sizeof(buf),
                      "release_all 日志行实测 %zu 行（基线 2）。> 2 ⇒ 有发射点绕过了 exchange 守卫；"
                      "< 2 ⇒ 可观测性退化",
                      logs.size());
        c.bad("T-12", buf);
        ok = false;
    }

    std::vector<bool> claimed(logs.size(), false);
    std::string summary;
    for (size_t g = 0; g < guards.size(); ++g)
    {
        const size_t gi = guards[g];
        std::smatch m;
        if (!std::regex_search(lines[gi], m, re_capture))
        {
            char buf[320];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行的 exchange(true) 没把返回值收进具名 bool 变量 ⇒ 构不成 if (!<变量>) "
                          "守卫（日志会退化成「每次都打」）",
                          gi + 1);
            c.bad("T-12", buf);
            ok = false;
            continue;
        }
        const std::string var = m[1].str();
        size_t log_at = 0;
        bool has_log = false;
        for (size_t j = gi + 1; j < lines.size() && j <= gi + kEmitWindow; ++j)
        {
            if (has(lines[j], kLogNeedle))
            {
                log_at = j;
                has_log = true;
                break;
            }
        }
        if (!has_log)
        {
            char buf[352];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行的 exchange(true) 之后 %zu 行内找不到 release_all 日志行 ⇒ 守卫与发射点"
                          "脱节（日志丢失）",
                          gi + 1, kEmitWindow);
            c.bad("T-12", buf);
            ok = false;
            continue;
        }
        const std::regex re_if("^\\s*if\\s*\\(\\s*!\\s*" + var + "\\s*\\)");
        bool has_if = false;
        for (size_t j = gi + 1; j < log_at; ++j)
        {
            if (std::regex_search(lines[j], re_if))
            {
                has_if = true;
                break;
            }
        }
        if (!has_if)
        {
            char buf[384];
            std::snprintf(buf, sizeof(buf),
                          "第 %zu 行的 exchange(true) 收进 %s，但到第 %zu 行的 release_all 日志之间没有 "
                          "if (!%s) ⇒ 日志会从「首次一行」退化成「每次都打」",
                          gi + 1, var.c_str(), log_at + 1, var.c_str());
            c.bad("T-12", buf);
            ok = false;
        }
        for (size_t k = 0; k < logs.size(); ++k)
        {
            if (logs[k] == log_at)
                claimed[k] = true;
        }
        if (!summary.empty())
            summary += " / ";
        summary += "第 " + std::to_string(gi + 1) + " 行(" + var + ")";
    }

    // d. 每行 release_all 日志都必须被某个守卫认领（无认领 = 无守卫的发射点）。
    for (size_t k = 0; k < logs.size(); ++k)
    {
        if (claimed[k])
            continue;
        char buf[352];
        std::snprintf(buf, sizeof(buf),
                      "第 %zu 行的 release_all 日志前面 %zu 行内没有 exchange(true) 守卫 ⇒ 无守卫的发射点"
                      "（每走一次就打一行）",
                      logs[k] + 1, kEmitWindow);
        c.bad("T-12", buf);
        ok = false;
    }

    // e. store(...) 紧挨着 release_all 日志 = 发射点用 store 而不是 exchange。
    for (size_t s : stores)
    {
        for (size_t j = s + 1; j < lines.size() && j <= s + kEmitWindow; ++j)
        {
            if (!has(lines[j], kLogNeedle))
                continue;
            char buf[384];
            std::snprintf(buf, sizeof(buf),
                          "发射点用了 store 而不是 exchange：第 %zu 行的 g_release_all.store(...) 紧接着"
                          "第 %zu 行就是 release_all 日志 ⇒ 拿不到旧值，日志会重复（同一处每走一次打一行）",
                          s + 1, j + 1);
            c.bad("T-12", buf);
            ok = false;
            break;
        }
    }

    if (ok)
        c.note("[T-12] 发射点 2/2 合规（exchange(true) 收值 + if (!<变量>) 才发 release_all 日志）: " +
               summary + "；store 版发射点 0 处");
    return ok;
}

// ===========================================================================
// 十五之二、T-13：放手后归还的唯一性
//
// 为什么不重排后面的编号：本节插在 T-12 之后；改叫「十六」要把后面五处标题整体后移，
//   而它们与本批无关（AGENTS.md §一.3：一次只做一件事），故取「十五之二」。
// 判据（全部扫剥注释后的 NgxBackend.cpp，精确相等、fail-closed）：
//   a. `destroy_instance();` 恰 3 行：少 ⇒ 归还被删；多 ⇒ 多出未登记的归还点。
//      基线 2 = create_instance 自身回滚 + create_recovery 回滚（两行行尾都带注释，必须先剥注释再 trim）。
//   b. `if (should_release_all())` 恰 1 行；从它到块内**第一个** `return StepResult::Stop;`（上限 24 行）之间
//      `destroy_instance();` 恰 1 行、`->Release(` 为 0 次（2026-12-06 M-3：dev 改由 ComPtr RAII 托管）。
//      ★ 不能套 kEmitWindow(=6)：if 到 return StepResult::Stop; 相距 18 行（M-3 去掉手写 Release 后）⇒ 必须容得下 18、但不能碰到下一处 `return StepResult::Stop;` 的 26。
//   c. `g_let_go_released = true;` 恰 1 行，且其后 kEmitWindow 行内恰 1 行 `destroy_instance();`：
//      闸门丢了（或与调用脱节）就是每帧重复 Reset 一遍池资源的 ComPtr。
//   d. `bool g_let_go_released = false;` 恰 1 行，且在 `std::atomic<bool> g_release_all` 之后 60 行内。
//      ★ 锚串不带 `{ false }`：那一行实为 `std::atomic<bool> g_release_all { false };`，带花括号假红。
//   e. `if (!g_let_go_released)` 恰 1 行，其后（跳过空行：剥注释会留空行，实施者在体内加注释不许假红）
//      的 8 个非空行依次是 `{` / `had_feature` / `had_pool` / 闸门 / 调用 / `log_ngx_error(L"ngx_core let_go …` / `static_cast<…>(instance_key), had_feature, had_pool);` / `}`。
//      丢了大括号 ⇒ 只有闸门赋值受 if 保护、调用每帧执行；destroy_instance() 幂等，
//      每帧把 5 张池纹理的 ComPtr 全 Reset 一遍：不崩、不打日志、玩家看不见 ⇒ 只能靠这条形状判据拦。
//   f. `struct DispatchContext` 内 `ComPtr<ID3D11Device> dev;` 恰 1 行（RAII 保证早退 Stop 不漏释放），
//      且 b 的同一个块内 `->Release(` 为 0 处（防 ComPtr 与裸 Release 混用导致双重释放）。
//
// fail-closed：数量不符 / 找不到 / 越界 ⇒ 红；绝不「0 命中 ⇒ 通过」；不用「≥ 下界」。
// ===========================================================================
bool check_t13(const Sources &src, Ctx &c)
{
    const std::vector<std::string> &lines = src.stripped[F_BACKEND];
    bool ok = true;

    // a. destroy_instance(); 调用行恰 3 行（基线 2 = create_instance 自身回滚 + create_recovery 回滚）。
    //    ★ 必须 trim：那两处行尾都带 // 注释，剥注释后行尾留空格 ⇒ 不 trim 会数成 1 行（假红）。
    std::vector<size_t> destroys;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (trim_copy(lines[i]) == "destroy_instance();")
            destroys.push_back(i);
    }
    if (destroys.size() != 3)
    {
        c.bad("T-13", "destroy_instance(); 调用行实测 " + std::to_string(destroys.size()) +
                          " 行（基线 3 = create_instance 回滚 + create_recovery 回滚 + 放手后归还）。"
                          "少 ⇒ 归还被删；多 ⇒ 多出未登记的归还点");
        ok = false;
    }

    // b/f 共用的块边界：`if (should_release_all())` 为 i0，块内第一个 `return StepResult::Stop;` 为 i1。
    std::vector<size_t> ifs;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (trim_copy(lines[i]) == "if (should_release_all())")
            ifs.push_back(i);
    }
    size_t i0 = 0;
    size_t i1 = 0;
    size_t in_block_destroy = 0;
    size_t in_block_release = 0;
    size_t dc_comptr = 0;
    if (ifs.size() != 1)
    {
        c.bad("T-13", "if (should_release_all()) 行实测 " + std::to_string(ifs.size()) +
                          " 行（基线 1）。0 ⇒ 全局放手早退判据被改；> 1 ⇒ 多出未登记的放手点");
        ok = false;
    }
    else
    {
        i0 = ifs[0];
        bool found_ret = false;
        for (size_t j = i0 + 1; j < lines.size() && j <= i0 + 24; ++j)
        {
            if (trim_copy(lines[j]) == "return StepResult::Stop;")
            {
                i1 = j;
                found_ret = true;
                break;
            }
        }
        if (!found_ret)
        {
            c.bad("T-13", "第 " + std::to_string(i0 + 1) +
                              " 行的 if (should_release_all()) 之后 24 行内没有 return StepResult::Stop;"
                              "（上限 24）⇒ 放手早退块的形状已变");
            ok = false;
        }
        else
        {
            for (size_t j = i0 + 1; j < i1; ++j)
            {
                const std::string t = trim_copy(lines[j]);
                if (t == "destroy_instance();")
                    ++in_block_destroy;
                in_block_release += occurrences(lines[j], "->Release(");
            }
            if (in_block_destroy != 1)
            {
                c.bad("T-13", "第 " + std::to_string(i0 + 1) + " 行的放手块（到第 " +
                                  std::to_string(i1 + 1) + " 行的 return StepResult::Stop;）内 destroy_instance(); 实测 " +
                                  std::to_string(in_block_destroy) + " 行（基线 1）⇒ 归还被挪出块或被删");
                ok = false;
            }
            // f. 放手块内绝不残留手写 ->Release(（防与 ComPtr 双重释放）。
            if (in_block_release != 0)
            {
                c.bad("T-13", "第 " + std::to_string(i0 + 1) + " 行的放手块（到第 " +
                                  std::to_string(i1 + 1) + " 行的 return StepResult::Stop;）内 ->Release( 实测 " +
                                  std::to_string(in_block_release) +
                                  " 处（期望 0：ComPtr RAII 下严禁混用裸 Release）");
                ok = false;
            }
        }
    }

    // f. struct DispatchContext 内必须以 ComPtr<ID3D11Device> dev; 托管所有权（保障放手早退自动释放）。
    {
        Span dc_span;
        std::string dc_err;
        if (!find_dispatch_context_span(lines, dc_span, dc_err))
        {
            c.bad("T-13", dc_err);
            ok = false;
        }
        else
        {
            for (size_t j = dc_span.begin; j <= dc_span.end; ++j)
            {
                if (trim_copy(lines[j]) == "ComPtr<ID3D11Device> dev;")
                    ++dc_comptr;
            }
            if (dc_comptr != 1)
            {
                c.bad("T-13", "struct DispatchContext 内 ComPtr<ID3D11Device> dev; 实测 " +
                                  std::to_string(dc_comptr) +
                                  " 行（基线 1）⇒ 退回裸指针会导致放手早退每帧泄漏 device 引用计数");
                ok = false;
            }
        }
    }

    // c. 一次性闸门恰 1 行，且其后 kEmitWindow 行内恰 1 行 destroy_instance();。
    std::vector<size_t> gates;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (trim_copy(lines[i]) == "g_let_go_released = true;")
            gates.push_back(i);
    }
    size_t gate_near = 0;
    if (gates.size() != 1)
    {
        c.bad("T-13", "g_let_go_released = true; 行实测 " + std::to_string(gates.size()) +
                          " 行（基线 1）。0 ⇒ 一次性闸门丢了（每帧重复 Reset 一遍 ComPtr）；"
                          "> 1 ⇒ 多出未登记的闸门");
        ok = false;
    }
    else
    {
        for (size_t j = gates[0] + 1; j < lines.size() && j <= gates[0] + kEmitWindow; ++j)
        {
            if (trim_copy(lines[j]) == "destroy_instance();")
                ++gate_near;
        }
        if (gate_near != 1)
        {
            c.bad("T-13", "第 " + std::to_string(gates[0] + 1) + " 行的闸门之后 " +
                              std::to_string(kEmitWindow) + " 行内 destroy_instance(); 实测 " +
                              std::to_string(gate_near) + " 行（基线 1）⇒ 闸门与归还调用脱节（形状变了）");
            ok = false;
        }
    }

    // d. 状态位声明恰 1 行，且在 `std::atomic<bool> g_release_all` 行之后 60 行内（进程级状态位段）。
    //    ★ 锚串**不带** { false }：那一行实为 `std::atomic<bool> g_release_all { false };`，带花括号假红。
    std::vector<size_t> decls;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (trim_copy(lines[i]) == "bool g_let_go_released = false;")
            decls.push_back(i);
    }
    size_t decl_anchor = 0;
    bool decl_anchor_found = false;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (has(lines[i], "std::atomic<bool> g_release_all"))
        {
            decl_anchor = i;
            decl_anchor_found = true;
            break;
        }
    }
    if (decls.size() != 1)
    {
        c.bad("T-13", "bool g_let_go_released = false; 声明行实测 " + std::to_string(decls.size()) +
                          " 行（基线 1）⇒ 状态位被删或被复制");
        ok = false;
    }
    else if (!decl_anchor_found)
    {
        c.bad("T-13", "找不到进程级状态位锚行 std::atomic<bool> g_release_all ⇒ 这一段被重排了");
        ok = false;
    }
    else if (decls[0] < decl_anchor)
    {
        c.bad("T-13", "bool g_let_go_released 声明在第 " + std::to_string(decls[0] + 1) +
                          " 行，在 g_release_all 锚行（第 " + std::to_string(decl_anchor + 1) +
                          " 行）之前 ⇒ 状态位不在进程级状态位段内");
        ok = false;
    }
    else if (decls[0] - decl_anchor > 60)
    {
        c.bad("T-13", "bool g_let_go_released 声明距 g_release_all 锚行 " +
                          std::to_string(decls[0] - decl_anchor) + " 行（上限 60）⇒ 状态位挪出进程级状态位段");
        ok = false;
    }

    // e. 守卫形：`if (!g_let_go_released)` 之后（跳过空行）恰 8 个非空行
    //    `{` / 快照 2 行 / 闸门 / 调用 / 日志 2 行 / `}`。丢大括号 ⇒ 只有闸门赋值受 if 保护、调用每帧执行。
    std::vector<size_t> guards;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (trim_copy(lines[i]) == "if (!g_let_go_released)")
            guards.push_back(i);
    }
    size_t body_lines = 0;
    if (guards.size() != 1)
    {
        c.bad("T-13", "if (!g_let_go_released) 行实测 " + std::to_string(guards.size()) +
                          " 行（基线 1）⇒ 一次性守卫被删或被复制");
        ok = false;
    }
    else
    {
        static const char *kBody[8] = {"{",
                                      "const int had_feature = (g_inst.feature != nullptr) ? 1 : 0;",
                                      "const int had_pool    = g_inst.key_valid ? 1 : 0;",
                                      "g_let_go_released = true;",
                                      "destroy_instance();",
                                      "log_ngx_error(L\"ngx_core let_go destroy_called=1 inst=0x%llX had_feature=%d had_pool=%d\",",
                                      "static_cast<unsigned long long>(instance_key), had_feature, had_pool);",
                                      "}"};
        bool body_ok = true;
        for (size_t j = guards[0] + 1; j < lines.size() && body_lines < 8; ++j)
        {
            const std::string t = trim_copy(lines[j]);
            if (t.empty())
                continue; // 剥注释会留空行：实施者在守卫体里加注释不许假红
            if (t != kBody[body_lines])
            {
                c.bad("T-13", "第 " + std::to_string(guards[0] + 1) +
                                  " 行的 if (!g_let_go_released) 之后第 " + std::to_string(body_lines + 1) +
                                  " 个非空行实测 [" + t + "]，期望 [" + kBody[body_lines] +
                                  "] ⇒ 守卫体形状不符（丢大括号 = 只有闸门赋值受 if 保护、调用每帧执行）");
                ok = false;
                body_ok = false;
                break;
            }
            ++body_lines;
        }
        if (body_ok && body_lines != 8)
        {
            c.bad("T-13", "第 " + std::to_string(guards[0] + 1) +
                              " 行的 if (!g_let_go_released) 之后只找到 " + std::to_string(body_lines) +
                              " 个非空行（基线 8）");
            ok = false;
        }
    }

    if (ok)
        c.note("[T-13] 归还点唯一：destroy_instance(); " + std::to_string(destroys.size()) + " 行（放手块内 " +
               std::to_string(in_block_destroy) + " 行）/ ComPtr<ID3D11Device> dev; " + std::to_string(dc_comptr) +
               " 行 / 块内 ->Release( " + std::to_string(in_block_release) +
               " 处 / 闸门 " + std::to_string(gates.size()) + " 行且其后 " + std::to_string(kEmitWindow) +
               " 行内有调用 " + std::to_string(gate_near) + " 行 / 声明 " + std::to_string(decls.size()) +
               " 行 / 守卫体 " + std::to_string(body_lines) + " 行 == { 快照2 闸门 调用 日志2 }");
    return ok;
}

// ===========================================================================
// 十五之三、T-14：四个选档函数只能定义在 NgxParamMap.cpp、声明在 NgxParamMap.h、后端零引用
//
// 背景：quality_from_ratio / perf_quality_for_create / decide_create_quality / rewrite_interval_pick
//   搬进 ngx_param_map 之后，没有任何既有判据防止「后端再抄一份」或「头文件里顺手写个 inline 定义」。
//   同族判据 T-5 只钉 same_feature_input_key，管不到这四个名字。
// 形态判定（三个易错点，逐条对应 SDS §8.1）：
//   ① 不能只看「本行是否以 ; 结尾」：decide_create_quality 的声明跨两行（首行以 , 结尾）
//      ⇒ 必须从候选行起向下拼接到**首个 { 或 ;** 为止；
//   ② 拼接最多 6 行，防病态输入把整文件拼成一串；
//   ③ 文件定位一律用 kFiles[f].rel / F_* 枚举（保持单一表项，方便后续维护）。
// 三条腿：a 定义（.cpp 恰 1 / 其余 0）、b 声明（.h 恰 1 / 其余 0）、
//   c 后端剥注释后 quality_from_ratio 与 perf_quality_for_create 各 0 次。
// 自证负例：N21（后端插一处 quality_from_ratio 调用）打红 c 腿；N22（.h 里把
//   perf_quality_for_create 的声明换成定义）打红 a + b 腿。两者 mask 都是 1 << 14。
// ===========================================================================
bool check_t14(const Sources &src, Ctx &c)
{
    struct NameSpec
    {
        const char *name;
        bool backend_must_be_zero;
    };
    static const NameSpec kNames[] = {
        {"quality_from_ratio", true},
        {"perf_quality_for_create", true},
        {"decide_create_quality", false},
        {"rewrite_interval_pick", false},
    };
    static const int kScope[] = {F_PARAMMAP_H, F_PARAMMAP_CPP, F_BACKEND};

    bool ok = true;
    int def[3] = {0, 0, 0};    // 0 = .h, 1 = .cpp, 2 = 后端
    int decl[3] = {0, 0, 0};
    size_t backend_ref_qfr = 0;
    size_t backend_ref_pqfc = 0;

    for (const NameSpec &ns : kNames)
    {
        const std::regex re("^(?:static\\s+|inline\\s+)?(?:int|QualityRewrite|QualityDecision)\\s+" +
                            std::string(ns.name) + "\\s*\\(");
        int name_def[3] = {0, 0, 0};
        int name_decl[3] = {0, 0, 0};
        for (int fi = 0; fi < 3; ++fi)
        {
            const int f = kScope[fi];
            const std::vector<std::string> &lines = src.stripped[f];
            for (size_t i = 0; i < lines.size(); ++i)
            {
                if (!line_matches(lines[i], re))
                    continue;
                // 从候选行起向下拼接（最多 6 行），到**首次**出现 { 或 ; 为止。
                bool found_brace = false;
                bool found_semi = false;
                std::string joined;
                for (size_t k = i; k < lines.size() && k < i + 6; ++k)
                {
                    joined += lines[k];
                    const size_t brace = joined.find('{');
                    const size_t semi = joined.find(';');
                    if (brace != std::string::npos && (semi == std::string::npos || brace < semi))
                    {
                        found_brace = true;
                        break;
                    }
                    if (semi != std::string::npos)
                    {
                        found_semi = true;
                        break;
                    }
                }
                if (found_brace)
                {
                    ++name_def[fi];
                }
                else if (found_semi)
                {
                    ++name_decl[fi];
                }
                else
                {
                    c.bad("T-14", std::string("名字 ") + ns.name + " 在 " + kFiles[f].rel + " 第 " +
                                      std::to_string(i + 1) + " 行的候选形态 6 行内没有 { 或 ;");
                    ok = false;
                }
            }
        }

        // a 腿：定义只能在 .cpp 恰 1 处。
        if (name_def[1] != 1 || name_def[0] != 0 || name_def[2] != 0)
        {
            char buf[320];
            std::snprintf(buf, sizeof(buf), "%s 的定义形态 H/CPP/后端 = %d/%d/%d（基线 0/1/0）",
                          ns.name, name_def[0], name_def[1], name_def[2]);
            c.bad("T-14", buf);
            ok = false;
        }
        // b 腿：声明只能在 .h 恰 1 处。
        if (name_decl[0] != 1 || name_decl[1] != 0 || name_decl[2] != 0)
        {
            char buf[320];
            std::snprintf(buf, sizeof(buf), "%s 的声明形态 H/CPP/后端 = %d/%d/%d（基线 1/0/0）",
                          ns.name, name_decl[0], name_decl[1], name_decl[2]);
            c.bad("T-14", buf);
            ok = false;
        }
        for (int fi = 0; fi < 3; ++fi)
        {
            def[fi] += name_def[fi];
            decl[fi] += name_decl[fi];
        }

        // c 腿：后端剥注释后这两个名字必须 0 次（decide_create_quality 是调用点，不在此列）。
        if (ns.backend_must_be_zero)
        {
            size_t n = 0;
            for (const std::string &l : src.stripped[F_BACKEND])
                n += occurrences(l, ns.name);
            if (n != 0)
            {
                char buf[320];
                std::snprintf(buf, sizeof(buf), "%s 在后端剥注释后出现 %zu 次（基线 0）", ns.name, n);
                c.bad("T-14", buf);
                ok = false;
            }
            if (std::strcmp(ns.name, "quality_from_ratio") == 0)
                backend_ref_qfr = n;
            else
                backend_ref_pqfc = n;
        }
    }

    char buf[384];
    std::snprintf(buf, sizeof(buf),
                  "[T-14] 定义 H/CPP/后端=%d/%d/%d 声明 H/CPP/后端=%d/%d/%d 后端引用 qfr/pqfc=%zu/%zu"
                  "（基线 0/4/0、4/0/0、0/0）",
                  def[0], def[1], def[2], decl[0], decl[1], decl[2], backend_ref_qfr, backend_ref_pqfc);
    c.note(buf);
    return ok;
}

// ===========================================================================
// 十五之四、T-15：typed 表项与 NgxBackend.cpp 的 Set/Get 调用点必须对应得上，且四种 kind 齐全
//
// 背景（2026-12-02 的 typed setter 改动；2026-12-07 表已拆至 NgxParamSpec.h）：每个参数一个 constexpr 表项
//   （inline constexpr ParamSpec kParamXxx{NVSDK_NGX_Parameter_Xxx, ParamKind::yyy};），
//   调用点把表项本身写成实参（set_typed<ngxguard::kParamXxx>）。名字与 kind 都只来自表项，
//   编译器用 Spec.kind 选 Setter 分支、用 Spec.name 写参数名，值类型再与 kind_value_t 比对。
// Set 侧六条腿（a–f）：
//   a 表项解析：每个表项必须是 inline constexpr ParamSpec kParamXxx{MACRO, ParamKind::kind};
//     允许跨行（长宏名会折行）；表项变量名与宏名都不得重复；出现次数必须等于声明关键字次数
//     （防止有表项写坏、正则漏掉后集合仍然“相等”）；
//   b 调用点解析：剥注释后同时识别两种形态 ——
//       · 未迁移：set_<后缀>(第一实参, NVSDK_NGX_Parameter_*, ...)
//       · 已迁移：set_typed<[ngxguard::]kParamXxx>(第一实参, ...)
//     第一实参只要求是标识符（g_params / p / params / param 都接受），不把变量名当代理；
//     set_typed 的 (名字, kind) 从表里查，代码里不出现名字字面量与 ParamKind；
//   c 集合相等：表的 (名字|kind) 集合 == 代码的 (名字|kind) 集合，且两侧都 > 0；
//     同名出现两种 kind ⇒ 红；代码引用表里没有的表项 ⇒ 红；
//   d kind 集合：表里必须同时出现 u32/i32/f32/tex 四种，少一种或多一种都红。
//     ★ 不数「显式实例化几行」：C1 没有显式实例化，模板体由试点 6 处隐式实例化。
//   e 名字漂移：每个表项必须有一条 static_assert(same_name(kParamXxx.name, MACRO), ...)；
//     这条把「变量名叫 Width、宏却写成 Height」钉成编译期错误，文本判据再查它确实存在。
//   f 语义通道：typed 调用行的下一非空行若是 NGX_VT_GUARD_LOG(<宏>, ...)，
//     则该宏必须等于表项初始化式里的宏（仅日志行不动时，同 kind 试点互换会红；整体互换抓不到）。
// Get 侧三条腿（g，2026-12-03 增，§29 第 2 件）：与 Set 侧不同，Get 侧**不做**集合相等 ——
//   28 条表项并非每条都有 Get 调用点，合法覆盖是 diag_check_create_params 的 5 处回读 + query_dlss_optimal_range 的 2 处（OutWidth/OutHeight），
//   故用「期望计数」判据（kExpectedGetTypedCalls），部分回退成手写 get_* 就红。三条腿：
//     g1 每个 get_typed<kParamXxx> 引用的表项必须存在于表里（否则红）；
//     g2 解析到的 get_typed 调用点数必须恰好等于 kExpectedGetTypedCalls（漏迁/多迁都红）；
//     g3 语义通道：get_typed 调用行的下一非空行若是 NGX_VT_GUARD_LOG(<宏>, ...)，
//        该宏必须等于表项宏（仅日志行不动时，同 kind 换表项会红；调用行与日志行**整体互换**
//        仍绿 —— 与 Set 侧 R2b 同型的残余，本腿不覆盖）。
//        ★ 2026-12-05 补：整体互换会让被换掉的那个写入点**失去回读**（回读集合是集合，
//          重复项不计数）⇒ T-16 腿 i 咬得住，N43 就是这一形态。
//   ★ Get 侧不并入 c 的 code_pairs/table_pairs，也不扩 untyped_re：NgxBackend.cpp 另有
//     6 处 get_* 用的参数名（SuperSampling_Available / DLSSOptimalSettingsCallback /
//     DLSS_Get_Dynamic_Max/Min_Render_Width/Height）不在 28 条表里，纳入会造假红
//     （Sharpness 的 Get 已于 2026-12-04 删除，不再有调用点）；
//     OutWidth / OutHeight 两处（在 query_dlss_optimal_range）已改走 get_typed，纳入 g2/g3。
// 实测（2026-12-20）：39 处 set_* 调用（18 处 set_typed + 4 处 set_tex 本地外壳 +
//   17 处 set_frame_params_batch 内的 set_raw_checked）、28 个表项、28 个 pair；已无裸 set_u32/set_i32/set_f32 写点。
// 2026-12-03（§29 第 2 件）：另固定 7 处 get_typed（diag_check_create_params 5 + query_dlss_optimal_range 2，
//   2026-12-05 由 5 增至 7），由 kExpectedGetTypedCalls 钉住。
// P2 注意：若改成别的写法（先取函数指针再调用等），必须同步改相应正则（共 10 个 std::regex 对象：
//   表项两个 / Set 调用点（typed、untyped、tex、批量签名/调用/键名六个）/ Get 调用点 / 日志行，
//   其中日志行那一个 set、tex、get 三侧共用）；否则 code_matches / get_typed_matches 计数对不上
//   会 fail-closed 红，而不是静默绿。
// ===========================================================================

// Get 侧 typed 调用点的期望计数（T-15 g 腿，2026-12-03）：合法覆盖是 diag_check_create_params
// 的 5 处回读（Width / Height / OutWidth / OutHeight / PerfQualityValue）+ query_dlss_optimal_range
// 的 2 处（OutWidth / OutHeight，2026-12-05 纳入）⇒ 7 处调用只涉及 5 个表项。
// 为什么钉死计数而不是判「> 0」：Get 侧没有与 28 条表项一一对应的调用点，集合相等无从做起；
//   钉死期望值后，7 处里回退 1 处（6 != 7）也会红 —— 这正是「部分回退」这条缺陷形态。
// 将来若合法增删 Get 侧 typed 调用，必须同步改这里：有意为之，强制改动者看一眼
//   （与 kCheckCount 同一种显式基线风格）。
constexpr size_t kExpectedGetTypedCalls = 7;

// Set 侧调用点的期望计数（T-15 b 腿，2026-12-05 增；2026-12-20 随批量写入更新）：
//   set_typed 18 处（apply_render_preset 6 + create_feature 8 + query_dlss_optimal_range 4）；
//   set_tex 4 处（create_feature 4；dispatch 侧已并入 set_frame_params_batch）；
//   set_frame_params_batch 内 set_raw_checked 17 处（dispatch 12 非 tex + 5 tex）。
//   为什么三个数分开钉：code_matches 是四侧之和，一侧漏一处会被别处掩盖；
//   各自一个计数，才等价于 Get 侧 g2 的那颗牙。
constexpr size_t kExpectedSetTypedCalls = 18;
constexpr size_t kExpectedTexSetTypedCalls = 4;
constexpr size_t kExpectedBatchSetCalls = 17;

bool check_t15(const Sources &src, Ctx &c)
{
    bool ok = true;
    const std::vector<std::string> &guard = src.stripped[F_PARAMSPEC_H];
    const std::vector<std::string> &guard_h = src.stripped[F_GUARD_H];
    const std::vector<std::string> &back = src.stripped[F_BACKEND];
    std::string guard_text;
    std::string guard_h_text;
    std::string back_text;
    for (size_t i = 0; i < guard.size(); ++i)
    {
        guard_text += guard[i];
        guard_text += '\n';
    }
    for (size_t i = 0; i < guard_h.size(); ++i)
    {
        guard_h_text += guard_h[i];
        guard_h_text += '\n';
    }
    for (size_t i = 0; i < back.size(); ++i)
    {
        back_text += back[i];
        back_text += '\n';
    }

    std::vector<std::string> tvar;
    std::vector<std::string> tmacro;
    std::vector<std::string> tkind;
    std::set<std::string> table_pairs;
    std::set<std::string> table_names;
    std::set<std::string> table_kinds;
    const std::regex entry_re(
        "inline\\s+constexpr\\s+ParamSpec\\s+(kParam[A-Za-z0-9_]+)\\s*\\{\\s*"
        "(NVSDK_NGX_Parameter_[A-Za-z0-9_]+)\\s*,\\s*ParamKind::(u32|i32|f32|tex)\\s*\\}\\s*;");
    for (std::sregex_iterator it(guard_text.begin(), guard_text.end(), entry_re), end; it != end; ++it)
    {
        const std::string v = (*it)[1].str();
        const std::string name = (*it)[2].str();
        const std::string kind = (*it)[3].str();
        bool dup = false;
        for (size_t i = 0; i < tvar.size(); ++i)
        {
            if (tvar[i] == v)
            {
                c.bad("T-15", "表项变量名重复: " + v);
                dup = true;
            }
            if (tmacro[i] == name)
            {
                c.bad("T-15", "表里出现重复的参数名: " + name);
                dup = true;
            }
        }
        if (dup)
            ok = false;
        tvar.push_back(v);
        tmacro.push_back(name);
        tkind.push_back(kind);
        table_pairs.insert(name + "|" + kind);
        table_names.insert(name);
        table_kinds.insert(kind);
    }
    if (tvar.empty())
    {
        c.bad("T-15", "NgxParamSpec.h 剥注释后解析到 0 个 ParamSpec 表项（fail-closed）");
        return false;
    }
    size_t decl_hits = 0;
    for (size_t p = 0; (p = guard_text.find("inline constexpr ParamSpec", p)) != std::string::npos; ++p)
        ++decl_hits;
    if (decl_hits != tvar.size())
    {
        c.bad("T-15", "声明关键字出现 " + std::to_string(decl_hits) + " 次，但只解析到 " +
                          std::to_string(tvar.size()) + " 个合法表项（有表项写坏或跨行形态未覆盖）");
        ok = false;
    }

    // e 名字漂移：每个表项都要有一条 same_name(kParamXxx.name, MACRO) 断言。
    const std::regex assert_re(
        "same_name\\s*\\(\\s*(kParam[A-Za-z0-9_]+)\\s*\\.name\\s*,\\s*"
        "(NVSDK_NGX_Parameter_[A-Za-z0-9_]+)\\s*\\)");
    std::set<std::string> asserted;
    size_t assert_hits = 0;
    for (std::sregex_iterator it(guard_text.begin(), guard_text.end(), assert_re), end; it != end; ++it)
    {
        const std::string v = (*it)[1].str();
        const std::string name = (*it)[2].str();
        ++assert_hits;
        for (size_t i = 0; i < tvar.size(); ++i)
        {
            if (tvar[i] == v && tmacro[i] == name)
                asserted.insert(v);
        }
    }
    for (size_t i = 0; i < tvar.size(); ++i)
    {
        if (asserted.count(tvar[i]) == 0)
        {
            c.bad("T-15", "表项 " + tvar[i] + " 缺少 same_name(" + tvar[i] + ".name, " + tmacro[i] +
                              ") 断言（表项名与宏可能漂移）");
            ok = false;
        }
    }
    if (assert_hits != tvar.size())
    {
        c.bad("T-15", "same_name 断言有 " + std::to_string(assert_hits) + " 条，表项有 " +
                          std::to_string(tvar.size()) + " 个（必须一一对应）");
        ok = false;
    }

    // d kind 集合。
    const std::set<std::string> expected_kinds = {"u32", "i32", "f32", "tex"};
    for (const std::string &k : expected_kinds)
    {
        if (table_kinds.count(k) == 0)
        {
            c.bad("T-15", "表里缺少 kind: " + k + "（四种 kind 必须齐全）");
            ok = false;
        }
    }
    for (const std::string &k : table_kinds)
    {
        if (expected_kinds.count(k) == 0)
        {
            c.bad("T-15", "表里出现未知 kind: " + k);
            ok = false;
        }
    }

    // b 调用点解析。
    std::set<std::string> code_pairs;
    std::set<std::string> code_names;
    size_t code_matches = 0;
    size_t typed_sites = 0;
    const std::regex typed_re(
        "(?:ngxguard::)?set_typed\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>\\s*\\("
        "\\s*[A-Za-z_][A-Za-z0-9_]*\\s*,");
    for (std::sregex_iterator it(back_text.begin(), back_text.end(), typed_re), end; it != end; ++it)
    {
        const std::string v = (*it)[1].str();
        size_t idx = tvar.size();
        for (size_t i = 0; i < tvar.size(); ++i)
        {
            if (tvar[i] == v)
            {
                idx = i;
                break;
            }
        }
        if (idx == tvar.size())
        {
            c.bad("T-15", "代码引用了表里没有的表项: " + v + "（表漏行或写成别的标识符）");
            ok = false;
            continue;
        }
        code_pairs.insert(tmacro[idx] + "|" + tkind[idx]);
        code_names.insert(tmacro[idx]);
        ++code_matches;
        ++typed_sites;
    }
    const std::regex untyped_re(
        "(?:ngxguard::)?set_(u32|i32|f32|tex)\\s*\\(\\s*[A-Za-z_][A-Za-z0-9_]*\\s*,\\s*"
        "(NVSDK_NGX_Parameter_[A-Za-z0-9_]+)\\s*,");
    for (std::sregex_iterator it(back_text.begin(), back_text.end(), untyped_re), end; it != end; ++it)
    {
        const std::string kind = (*it)[1].str();
        const std::string name = (*it)[2].str();
        code_pairs.insert(name + "|" + kind);
        code_names.insert(name);
        ++code_matches;
    }
    // 2026-12-05（§29 第 5 件）：tex 调用点改走表项模板 set_tex<表项>，与 typed 侧同构解析。
    //   ★ 单独一份循环（不复用 untyped_re）：untyped_re 只认 set_tex( 第一实参是宏的旧形态，
    //     迁后命中 0；模板形态的表项名在尖括号里，必须单独取。
    size_t tex_sites = 0;
    const std::regex tex_re(
        "(?:ngxguard::)?set_tex\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>\\s*\\("
        "\\s*[A-Za-z_][A-Za-z0-9_]*\\s*,");
    for (std::sregex_iterator it(back_text.begin(), back_text.end(), tex_re), end; it != end; ++it)
    {
        const std::string v = (*it)[1].str();
        size_t idx = tvar.size();
        for (size_t i = 0; i < tvar.size(); ++i)
        {
            if (tvar[i] == v)
            {
                idx = i;
                break;
            }
        }
        if (idx == tvar.size())
        {
            c.bad("T-15", "代码引用了表里没有的表项: " + v + "（表漏行或写成别的标识符）");
            ok = false;
            continue;
        }
        code_pairs.insert(tmacro[idx] + "|" + tkind[idx]);
        code_names.insert(tmacro[idx]);
        ++code_matches;
        ++tex_sites;
    }
    // 2026-12-20：批量写入校验（第 10 个包装 set_frame_params_batch）。
    //   ★ 必须用 F_GUARD_H 的独立文本 guard_h / guard_h_text：上面的 guard / guard_text 来源是
    //     NgxParamSpec.h（F_PARAMSPEC_H），只用于解析表项；拿它扫批量函数会 0 命中。
    //   b 批量调用点：函数体内的 set_raw_checked<kParamXxx> 必须引用表项、上一条非空行是同表项 cur_key 赋值，
    //     且全部 set_raw_checked< 都落在 set_frame_params_batch 区间内。
    size_t batch_sites = 0;
    size_t batch_key_logs = 0;
    {
        const std::regex batch_sig_re("^inline __declspec\\(noinline\\) void set_frame_params_batch\\(");
        size_t sig_hits = 0;
        size_t sig_line = 0;
        for (size_t i = 0; i < guard_h.size(); ++i)
        {
            if (line_matches(guard_h[i], batch_sig_re))
            {
                ++sig_hits;
                sig_line = i;
            }
        }
        if (sig_hits != 1)
        {
            c.bad("T-15", "NgxParamGuard.h 里 set_frame_params_batch 签名行命中 " +
                              std::to_string(sig_hits) + " 行（要求恰好 1 行，fail-closed）");
            ok = false;
        }
        else
        {
            Span batch_span;
            if (!block_span(guard_h, sig_line, batch_span))
            {
                c.bad("T-15", "set_frame_params_batch 函数体找不到列 0 的 }（fail-closed）");
                ok = false;
            }
            else
            {
                const size_t back_raw_checked = occurrences(back_text, "set_raw_checked<");
                if (back_raw_checked != 0)
                {
                    c.bad("T-15", "NgxBackend.cpp 出现 set_raw_checked< " +
                                      std::to_string(back_raw_checked) +
                                      " 次（禁止绕过 set_frame_params_batch 直接调用）");
                    ok = false;
                }
                const std::regex batch_call_re(
                    "set_raw_checked\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>\\s*\\(\\s*param\\s*,");
                const std::regex batch_key_re(
                    "^\\s*cur_key\\s*=\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\.name\\s*;\\s*$");
                for (size_t i = batch_span.begin; i <= batch_span.end; ++i)
                {
                    std::smatch bm;
                    if (!std::regex_search(guard_h[i], bm, batch_call_re))
                        continue;
                    const std::string v = bm[1].str();
                    size_t idx = tvar.size();
                    for (size_t k = 0; k < tvar.size(); ++k)
                    {
                        if (tvar[k] == v)
                        {
                            idx = k;
                            break;
                        }
                    }
                    if (idx == tvar.size())
                    {
                        c.bad("T-15", "批量写入引用了表里没有的表项: " + v + "（表漏行或写成别的标识符）");
                        ok = false;
                        continue;
                    }
                    code_pairs.insert(tmacro[idx] + "|" + tkind[idx]);
                    code_names.insert(tmacro[idx]);
                    ++code_matches;
                    ++batch_sites;
                    // 批量语义通道：上一非空行必须是同一表项的 cur_key 赋值，否则崩溃键名归因会错位。
                    size_t j = i;
                    bool found_prev = false;
                    while (j > batch_span.begin)
                    {
                        --j;
                        if (!is_blank(guard_h[j]))
                        {
                            found_prev = true;
                            break;
                        }
                    }
                    std::smatch km;
                    if (!found_prev || !std::regex_search(guard_h[j], km, batch_key_re))
                    {
                        c.bad("T-15", "set_raw_checked<" + v +
                                          "> 上一非空行不是 cur_key 赋值（批量语义通道）");
                        ok = false;
                    }
                    else if (km[1].str() != v)
                    {
                        c.bad("T-15", "批量语义通道不符: set_raw_checked<" + v +
                                          "> 的上一行 cur_key 是 " + km[1].str());
                        ok = false;
                    }
                    else
                    {
                        ++batch_key_logs;
                    }
                }
                const size_t raw_checked_hits = occurrences(guard_h_text, "set_raw_checked<");
                if (raw_checked_hits != batch_sites)
                {
                    c.bad("T-15", "NgxParamGuard.h 里 set_raw_checked< 共 " +
                                      std::to_string(raw_checked_hits) + " 处，函数体内解析到 " +
                                      std::to_string(batch_sites) +
                                      " 处（有调用落在 set_frame_params_batch 外）");
                    ok = false;
                }
            }
        }
    }
    if (batch_sites != kExpectedBatchSetCalls || batch_key_logs != kExpectedBatchSetCalls)
    {
        c.bad("T-15", "批量写入调用点 " + std::to_string(batch_sites) + " 处 / 键名通道 " +
                          std::to_string(batch_key_logs) + " 处，期望均为 " +
                          std::to_string(kExpectedBatchSetCalls) + " 处（fail-closed）");
        ok = false;
    }
    // f 语义通道（2026-12-02 增，R2-A6）：typed 调用行的下一非空行若是
    //   NGX_VT_GUARD_LOG(<宏>, ...)，则该宏必须等于该表项初始化式里的宏。编译器只看值类型，
    //   两个同 kind 试点的模板实参互换后仍是 int ⇒ 编译绿；仅当日志行不动时，这条文本判据把互换变红；两行整体互换仍绿（R2b 残余）。
    const std::regex log_re("^\\s*NGX_VT_GUARD_LOG\\s*\\(\\s*(NVSDK_NGX_Parameter_[A-Za-z0-9_]+)\\s*,");
    size_t typed_logs = 0;
    for (size_t i = 0; i < back.size(); ++i)
    {
        std::smatch tm;
        if (!std::regex_search(back[i], tm, typed_re))
            continue;
        size_t idx = 0;
        while (idx < tvar.size() && tvar[idx] != tm[1].str())
            ++idx;
        size_t j = i + 1;
        while (j < back.size() && back[j].find_first_not_of(" \t") == std::string::npos)
            ++j;
        std::smatch lm;
        if (idx == tvar.size() || j == back.size() || !std::regex_search(back[j], lm, log_re))
            continue;
        ++typed_logs;
        if (lm[1].str() != tmacro[idx])
        {
            c.bad("T-15", "语义通道不符: " + tvar[idx] + " 的表项宏是 " + tmacro[idx] +
                              "，紧跟的日志写的是 " + lm[1].str());
            ok = false;
        }
    }
    if (typed_logs == 0)
    {
        c.bad("T-15", "试点行都没有可对照的 NGX_VT_GUARD_LOG（语义通道判据无法变红，fail-closed）");
        ok = false;
    }
    // f 语义通道（tex 侧，2026-12-05 增）：与 typed 侧同构；tex 用自己的计数器，不并进 typed_logs。
    //   为什么必须另设覆盖闸门 tex_logs == 4：4 条 tex 日志若被整批删掉，逐条比对循环一次都不进，
    //   只靠「不匹配才红」会安静地全绿（与 Get 侧 g2 同型的弱化）。
    size_t tex_logs = 0;
    for (size_t i = 0; i < back.size(); ++i)
    {
        std::smatch tm;
        if (!std::regex_search(back[i], tm, tex_re))
            continue;
        size_t idx = 0;
        while (idx < tvar.size() && tvar[idx] != tm[1].str())
            ++idx;
        size_t j = i + 1;
        while (j < back.size() && back[j].find_first_not_of(" \t") == std::string::npos)
            ++j;
        std::smatch lm;
        if (idx == tvar.size() || j == back.size() || !std::regex_search(back[j], lm, log_re))
            continue;
        ++tex_logs;
        if (lm[1].str() != tmacro[idx])
        {
            c.bad("T-15", "tex 语义通道不符: " + tvar[idx] + " 的表项宏是 " + tmacro[idx] +
                              "，紧跟的日志写的是 " + lm[1].str());
            ok = false;
        }
    }
    if (tex_logs != kExpectedTexSetTypedCalls)
    {
        c.bad("T-15", "tex 语义通道只有 " + std::to_string(tex_logs) + " 处可对照，期望 " +
                          std::to_string(kExpectedTexSetTypedCalls) + "（判据弱化，fail-closed）");
        ok = false;
    }
    // b 计数闸门（2026-12-05 增）：code_matches 是 typed + untyped + tex + batch 之和（迁后 untyped 命中 0），
    //   不能拿它当 39 的闸门 ⇒ set_typed / set_tex / batch 各钉一个独立计数。
    if (typed_sites != kExpectedSetTypedCalls)
    {
        c.bad("T-15", "Set 侧 set_typed 调用点 " + std::to_string(typed_sites) + " 处，期望 " +
                          std::to_string(kExpectedSetTypedCalls) +
                          " 处（有调用点回退成手写 set_*，或新增/删除后没同步 kExpectedSetTypedCalls）");
        ok = false;
    }
    if (tex_sites != kExpectedTexSetTypedCalls)
    {
        c.bad("T-15", "Set 侧 set_tex 调用点 " + std::to_string(tex_sites) + " 处，期望 " +
                          std::to_string(kExpectedTexSetTypedCalls) +
                          " 处（有调用点回退成旧写法，或新增/删除后没同步 kExpectedTexSetTypedCalls）");
        ok = false;
    }
    if (code_matches == 0)
    {
        c.bad("T-15", "NgxBackend.cpp 剥注释后解析到 0 处 set_* / set_typed / 批量写入调用（fail-closed）");
        return false;
    }

    // g Get 侧（2026-12-03 增，§29 第 2 件）：三条腿见本节标题注释（g1 表项存在 / g2 期望计数 /
    //   g3 语义通道）。单独一份循环，**不复用** Set 侧 f 腿的实现 —— 避免改动 Set 侧判据语义。
    const std::regex get_typed_re(
        "(?:ngxguard::)?get_typed\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>\\s*\\("
        "\\s*[A-Za-z_][A-Za-z0-9_]*\\s*,");
    size_t get_typed_matches = 0;
    for (std::sregex_iterator it(back_text.begin(), back_text.end(), get_typed_re), end; it != end; ++it)
    {
        const std::string v = (*it)[1].str();
        bool found = false;
        for (size_t i = 0; i < tvar.size(); ++i)
        {
            if (tvar[i] == v)
            {
                found = true;
                break;
            }
        }
        if (!found)
        {
            c.bad("T-15", "Get 侧代码引用了表里没有的表项: " + v + "（表漏行或写成别的标识符）");
            ok = false;
            continue;
        }
        ++get_typed_matches;
    }
    // g2 期望计数：Get 侧合法覆盖固定为 kExpectedGetTypedCalls 处（部分回退成手写 get_* 就红）。
    if (get_typed_matches != kExpectedGetTypedCalls)
    {
        c.bad("T-15", "Get 侧 typed 调用点 " + std::to_string(get_typed_matches) + " 处，期望 " +
                          std::to_string(kExpectedGetTypedCalls) +
                          " 处（有调用点回退成手写 get_*，或新增/删除后没同步 kExpectedGetTypedCalls）");
        ok = false;
    }
    // g3 语义通道：与 Set 侧 f 腿同形（调用行下一非空行若是日志行，宏必须等于表项宏）。
    //   ★ 残余（与 Set 侧 R2b 同型）：调用行与日志行**整体互换**仍绿 —— 本判据只抓「日志行原地不动」。
    size_t get_typed_logs = 0;
    for (size_t i = 0; i < back.size(); ++i)
    {
        std::smatch tm;
        if (!std::regex_search(back[i], tm, get_typed_re))
            continue;
        size_t idx = 0;
        while (idx < tvar.size() && tvar[idx] != tm[1].str())
            ++idx;
        size_t j = i + 1;
        while (j < back.size() && back[j].find_first_not_of(" \t") == std::string::npos)
            ++j;
        std::smatch lm;
        if (idx == tvar.size() || j == back.size() || !std::regex_search(back[j], lm, log_re))
            continue;
        ++get_typed_logs;
        if (lm[1].str() != tmacro[idx])
        {
            c.bad("T-15", "Get 侧语义通道不符: " + tvar[idx] + " 的表项宏是 " + tmacro[idx] +
                              "，紧跟的日志写的是 " + lm[1].str());
            ok = false;
        }
    }
    if (get_typed_logs != kExpectedGetTypedCalls)
    {
        c.bad("T-15", "Get 侧只有 " + std::to_string(get_typed_logs) +
                          " 处 typed 调用可对照 NGX_VT_GUARD_LOG，期望 " +
                          std::to_string(kExpectedGetTypedCalls) + " 处（语义通道判据弱化，fail-closed）");
        ok = false;
    }

    // c 集合相等 + 同名唯一 kind。
    for (const std::string &p : table_pairs)
    {
        if (code_pairs.count(p) == 0)
        {
            c.bad("T-15", "表里有、代码里没有: " + p);
            ok = false;
        }
    }
    for (const std::string &p : code_pairs)
    {
        if (table_pairs.count(p) == 0)
        {
            c.bad("T-15", "代码里有、表里没有: " + p);
            ok = false;
        }
    }
    for (const std::string &name : code_names)
    {
        std::set<std::string> kinds;
        for (const std::string &p : code_pairs)
        {
            const size_t bar = p.find('|');
            if (bar != std::string::npos && p.substr(0, bar) == name)
                kinds.insert(p.substr(bar + 1));
        }
        if (kinds.size() > 1)
        {
            c.bad("T-15", "同一个参数名出现了两种 kind（名字 " + std::to_string(code_names.size()) +
                              " 个 / pair " + std::to_string(code_pairs.size()) + " 个）: " + name);
            ok = false;
        }
    }

    c.note("T-15: 表 " + std::to_string(tvar.size()) + " 行 / Set 侧代码 " + std::to_string(code_matches) +
           " 处调用（typed " + std::to_string(typed_sites) + " / tex " + std::to_string(tex_sites) +
           " / batch " + std::to_string(batch_sites) + "，键名通道 " + std::to_string(batch_key_logs) +
           "） / " + std::to_string(table_pairs.size()) + " 个不同 pair / kind " +
           std::to_string(table_kinds.size()) + " 种 / Get 侧 typed " + std::to_string(get_typed_matches) +
           " 处（期望 " + std::to_string(kExpectedGetTypedCalls) + "）");
    return ok;
}
// ===========================================================================
// 十五之五、T-16：create_feature 的每个参数袋写入点必须能追到 key 字段或显式豁免
//
// 背景（2026-12-03，OPEN-ISSUES §29 第 3 件的替代手段）：T-6 只钉「CreateFeatureInputKey 的
//   结构体声明 / 比较链 / 单测扰动三处字段集相等」（2026-12-05 起扩到**六处**：另加填值点、
//   `key_fail` 日志实参、`key_retry` 日志实参）。若有人给 create_feature 新加一个 Set 而各处
//   **一致地**都不加 key 字段，T-6 全绿 —— 后果是 key 判「相同」⇒ 该重试的自愈被静默跳过。
//   本判据补的就是这一形态：函数体内的写入点集合 ↔ 结构体 key 字段集合，两个方向交叉核对。
// 为什么不直接重构 key：10 个 key 字段里只有 6 个与 NGX 参数 1:1（render_preset 是 1:6，
//   color_fmt / output_fmt / is_hdr 根本不是 NGX 参数）⇒ 硬并成一张参数表只会造出四不像；
//   且 key 的唯一使用点是 dispatch 的重试判据，路线图把该处（含 key 比对）排在阶段 5 重排。
// token 文法（四种写法，**刻意不互相换算**）：
//   typed:kParamXxx   ← set_typed<[ngxguard::]kParamXxx>(...)
//   macro:Xxx         ← set_tex/set_u32/set_i32/set_f32(第一实参, [ngxguard::]NVSDK_NGX_Parameter_Xxx,
//   tex:kParamXxx     ← set_tex<[ngxguard::]kParamXxx>(...)
//   call:apply_xxx    ← 行首缩进后紧跟的 apply_* 调用
//   若某处从 set_typed<kParamWidth> 改写成裸 set_u32(p, NVSDK_NGX_Parameter_Width, ...)，token 从
//   typed:Width 变成 macro:Width ⇒ 判据红并要求重新登记：写法变更本身值得确认一次。
// 判据（8 条腿，任一腿红 ⇒ T-16 红）：
//   a  剥注释后后端文本里 ^static bool create_feature\( 恰好 1 处，且函数体可定位（否则直接红）；
//   b  函数体内解析到的写入点**总数** == 映射表条数 + 豁免点表条数（两个数字由 sizeof 派生）；
//   c  每个解析到的 token 必须已登记（映射表 ∪ 豁免点表）；
//   d′ 每条登记的 token 必须真的出现在函数体里（反方向：登记了源码里没有）；
//   e  每条映射的 key_field 必须真的在结构体字段集 F1 里；
//   f  F1 的每个字段必须有来源（映射表 key_field ∪ key 字段豁免表）；
//   g  |F1| == kKeyFieldCount（字段数基线）。
//   i  回读覆盖（2026-12-05；腿名沿用计划里的 i：本条现有 a–g、d′ 是 a 的衍生，h 已被 T-19
//      的 `#if` / `#endif` 腿占用）：每个写入点必须「已被 diag_check_create_params 回读」或在
//      kReadBackExempt 里写明理由。另配两条正对照（回读集合 < 3 处 ⇒ 红；回读项必须对得上
//      typed: 写入点）与两条反向核对（豁免表里的 token 必须真的出现在写入点里；豁免行**不得**
//      指向已经被回读的表项 —— 否则它是一张永久的「不回读许可证」）。回读解析与 T-15 的
//      get_typed_re 逐字同源。
// 负例对照（SDS §2.5，每条腿都有可执行负例）：a←selfcheck 8a；b/c←N25；d′←N27；i←N43 / N44；
//   e←N26；f←N26 / N7 / N13；g←8b / N7 / N13。
// ★ 边界（不得夸大，与 SDS §7 同一口径）：
//   1. 这是**文本判据**：只证明「源码写入点 ↔ 登记表、结构体字段 ↔ 来源」对得上，不证明运行时行为；
//   2. 豁免理由的语义正确性只能人复核，判据查不出来；
//   3. ~~**不覆盖填值链路**~~ **已由 T-6 的 F4 覆盖（2026-12-05）**：只覆盖「每个字段都被赋值过」，
//      不覆盖来源对错；`perf_quality` 与 `is_hdr` 两处另有来源锚，其余 8 个字段的来源仍看不见；
//   4. **不覆盖回读的期望值来源**：腿 i 只保证「每个写入点有回读或被明确豁免」，不保证回读
//      拿到哪个值、与谁比（即与 Set 是否同源），也不保证新增回读在真机不会误报；
//   5. **不覆盖 apply_render_preset 内部**：只看到 call:apply_render_preset 一处，内部 6 个 preset 键
//      由 T-15 兜住；
//   6. **不覆盖 token 文法之外的写入形态**：裸 g_params->Set(...)、不在行首的 apply_*、将来新加的
//      参数袋写入包装，都不在上面四种文法内 ⇒ 腿 b 的计数闸门只能发现「已识别写法」的漏抓与增减。
//      改 create_feature 的写法时必须同步扩上面四条正则 —— 这是判据的已知盲区；
//   7. **「表里多一条」**：单边改动被腿 b（14≠13）与 d′ 挡住；只有「表 +1 且源码同时多一个重复
//      站点」这种刻意双边改动才可能全绿 —— 没有为此设计负例（已知边界）；
//   8. **第三张表 kKeyFieldExempt[] 是文档性豁免**：腿 f 只单向使用它（F1 ⊆ 映射 ∪ 豁免），
//      表里多写一行不会红；它不参与站点计数、也没有专属负例。
//   9. **回读缺口本身没有被消除**：kParamCreateFlags / kParamSubrectWidth / kParamSubrectHeight
//      三处仍没有回读，腿 i 只是让它们**显式**出现在 kReadBackExempt 里并写明理由；
//      `kParamCreateFlags` 的 Get 回读**未在真机验证过**（误报会走 set_mismatch ⇒
//      g_release_all），属已知缺口，不是已解决。
//  10. **第四张表 kReadBackExempt[] 与 kKeyFieldExempt 不同**：腿 i 三向使用它（表里多一条 ⇒
//      红；豁免行指向已被回读的表项 ⇒ 红）；且 macro: / call: 两类 token 只查豁免表、不与回读
//      集合比（名字空间不同）；豁免理由的正确性仍是人复核项，判据查不出来。
// ===========================================================================
struct KeyMapRow
{
    const char *token;       // 见上方的 token 文法（typed: / macro: / call:）
    const char *key_field;   // CreateFeatureInputKey 的字段名
};

struct SetExemptRow
{
    const char *token;
    const char *reason;      // 必须写清「为什么这个写入点不需要进 key」
};

struct ReadBackExemptRow
{
    const char *token;       // 与 kCreateSetKeyMap / kCreateSetExempt 同一 token 文法
    const char *why;         // 必须写清「为什么这个写入点不回读」（不是「不需要」）
};

struct KeyFieldExemptRow
{
    const char *field;       // CreateFeatureInputKey 的字段名
    const char *reason;
};

// 写入点 → key 字段（7 条）。顺序照 create_feature 的写入顺序（Width→Height→OutWidth→OutHeight→
//   PerfQuality→CreateFlags→apply），便于逐条对照；顺序本身不参与任何判定。
const KeyMapRow kCreateSetKeyMap[] = {
    {"typed:kParamWidth", "render_w"},
    {"typed:kParamHeight", "render_h"},
    {"typed:kParamOutWidth", "display_w"},
    {"typed:kParamOutHeight", "display_h"},
    {"typed:kParamPerfQualityValue", "perf_quality"},
    {"typed:kParamCreateFlags", "create_flags"},
    {"call:apply_render_preset", "render_preset"},
};

// 写入点豁免（6 条）：不进 key 的写入点必须在这里写明理由。
const SetExemptRow kCreateSetExempt[] = {
    {"typed:kParamSubrectWidth", "由 inst.rw 直接填入，与 Width 同源同值 ⇒ 自由度已被 render_w 覆盖"},
    {"typed:kParamSubrectHeight", "由 inst.rh 直接填入，同上（render_h）"},
    {"tex:kParamColor", "资源句柄不是参数；尺寸变化经 inst.rw/rh 体现、格式变化经 color_fmt 体现"},
    {"tex:kParamDepth", "同上（尺寸经 render_w/h）"},
    {"tex:kParamMotionVectors", "同上"},
    {"tex:kParamOutput", "同上（尺寸经 display_w/h）"},
};

// 回读豁免（8 条）：这 8 个写入点不回读，理由必须成立 —— 新增写入点若既不回读也不在这里 ⇒ 腿 i 红。
//   ★ 理由必须是真的（§二.2）：kParamCreateFlags 那条是「没做且未在真机验证」，不是「不需要」。
const ReadBackExemptRow kReadBackExempt[] = {
    {"typed:kParamCreateFlags",
     "Get 回读未在真机验证过；误报会走 set_mismatch ⇒ g_release_all（整局放手），代价远大于收益"},
    {"typed:kParamSubrectWidth", "与 Width 同源同值（都由 inst.rw 填入），回读 Width 已覆盖同源风险"},
    {"typed:kParamSubrectHeight", "与 Height 同源同值，同上"},
    {"tex:kParamColor",
     "tex 无法用 get_typed 回读（Getter<tex> 不存在；Get 侧出参是 void **），且资源句柄不是可比较的值"},
    {"tex:kParamDepth", "同上"},
    {"tex:kParamMotionVectors", "同上"},
    {"tex:kParamOutput", "同上"},
    {"call:apply_render_preset",
     "一次调用写 6 个 preset 键；逐个回读属另一个话题（preset 写错的表现是画面档位不对，不是静默丢弃）"},
};

// key 字段豁免（3 条）：结构体里不需要「写入点来源」的字段。★ 文档性豁免，腿 f 只单向使用。
const KeyFieldExemptRow kKeyFieldExempt[] = {
    {"color_fmt", "不是 NGX 参数；决定 Create.Flags 的 IsHDR 位来源与资源池建法"},
    {"output_fmt", "不是 NGX 参数；决定资源池建法"},
    {"is_hdr", "不是 NGX 参数；是 resolve_is_hdr 的决策结果，其影响已并入 create_flags"},
};

// 常量一律从表派生（§五.2）：不写第二个「13」，否则表与数字迟早不同步。
constexpr size_t kCreateSetKeyMapCount = sizeof(kCreateSetKeyMap) / sizeof(kCreateSetKeyMap[0]);
constexpr size_t kCreateSetExemptCount = sizeof(kCreateSetExempt) / sizeof(kCreateSetExempt[0]);
constexpr size_t kExpectedCreateFeatureSetSites = kCreateSetKeyMapCount + kCreateSetExemptCount;

// 回读豁免表条数（腿 i）：同样从表派生 —— 不许在 note 行或判定里写死第二个 8。
constexpr size_t kReadBackExemptCount = sizeof(kReadBackExempt) / sizeof(kReadBackExempt[0]);

bool check_t16(const Sources &src, Ctx &c)
{
    bool ok = true;
    const std::vector<std::string> &back = src.stripped[F_BACKEND];
    const std::vector<std::string> &h = src.stripped[F_PARAMMAP_H];

    // a 作用域：定义行恰好 1 处 + 函数体可定位。定位不到 ⇒ 后续腿无意义，直接红并返回
    //   （fail-closed：不许「读不到函数体 ⇒ 0 个写入点 ⇒ 恰好等于某个期望」这种假绿）。
    const std::regex re_def("^static bool create_feature\\(");
    size_t def = 0;
    size_t def_hits = 0;
    for (size_t i = 0; i < back.size(); ++i)
    {
        if (line_matches(trim_copy(back[i]), re_def))
        {
            ++def_hits;
            def = i;
        }
    }
    if (def_hits != 1)
    {
        c.bad("T-16", "后端文件里 ^static bool create_feature( 命中 " + std::to_string(def_hits) +
                          " 行（要求恰好 1 行；找不到作用域就必须报红，不能静默跳过）");
        return false;
    }
    Span span;
    if (!block_span(back, def, span))
    {
        c.bad("T-16", "create_feature 的函数体没有找到结束的右花括号");
        return false;
    }

    const std::regex re_typed(
        "(?:ngxguard::)?set_typed\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>");
    const std::regex re_macro(
        "(?:ngxguard::)?set_(?:tex|u32|i32|f32)\\s*\\(\\s*[A-Za-z_][A-Za-z0-9_]*\\s*,\\s*"
        "(?:ngxguard::)?NVSDK_NGX_Parameter_([A-Za-z0-9_]+)");
    const std::regex re_call("^[ \\t]+(apply_[A-Za-z0-9_]+)\\s*\\(");
    const std::regex re_tex("(?:ngxguard::)?set_tex\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>");

    std::vector<std::string> sites;
    for (size_t i = span.begin; i <= span.end; ++i)
    {
        for (std::sregex_iterator it(back[i].begin(), back[i].end(), re_typed), end; it != end; ++it)
            sites.push_back("typed:" + (*it)[1].str());
        for (std::sregex_iterator it(back[i].begin(), back[i].end(), re_tex), end; it != end; ++it)
            sites.push_back("tex:" + (*it)[1].str());
        for (std::sregex_iterator it(back[i].begin(), back[i].end(), re_macro), end; it != end; ++it)
            sites.push_back("macro:" + (*it)[1].str());
        std::smatch cm;
        if (std::regex_search(back[i], cm, re_call))
            sites.push_back("call:" + cm[1].str());
    }

    std::set<std::string> site_set(sites.begin(), sites.end());
    std::set<std::string> map_tokens;
    for (const KeyMapRow &r : kCreateSetKeyMap)
        map_tokens.insert(r.token);
    std::set<std::string> exempt_tokens;
    for (const SetExemptRow &r : kCreateSetExempt)
        exempt_tokens.insert(r.token);

    // b 写入点总数：漏抓与重复登记都会在这里显出数字。
    if (sites.size() != kExpectedCreateFeatureSetSites)
    {
        c.bad("T-16", "create_feature 里解析到 " + std::to_string(sites.size()) + " 个写入点，期望 " +
                          std::to_string(kExpectedCreateFeatureSetSites) + " 个（映射 " +
                          std::to_string(kCreateSetKeyMapCount) + " + 豁免 " +
                          std::to_string(kCreateSetExemptCount) +
                          "）；多/少都说明登记表与源码不同步，或出现了文法之外的写法（见边界 6）");
        ok = false;
    }

    // c 未登记写入点：每个解析到的 token 必须有归属。
    for (const std::string &s : sites)
    {
        if (map_tokens.count(s) == 0 && exempt_tokens.count(s) == 0)
        {
            c.bad("T-16", "未登记的写入点: " + s +
                              "（必须映射到一个 key 字段，或进豁免表并写明理由）");
            ok = false;
        }
    }

    // d′ 反向：登记了但 create_feature 里没有（站点被删 / 被换成另一个已登记站点）。
    for (const std::string &t : map_tokens)
    {
        if (site_set.count(t) == 0)
        {
            c.bad("T-16", "映射表登记了 " + t + "，但 create_feature 函数体里没有这个写入点");
            ok = false;
        }
    }
    for (const std::string &t : exempt_tokens)
    {
        if (site_set.count(t) == 0)
        {
            c.bad("T-16", "豁免表登记了 " + t + "，但 create_feature 函数体里没有这个写入点");
            ok = false;
        }
    }

    // i 回读覆盖（2026-12-05）：写入点必须「已被 diag_check_create_params 回读」或在
    //   kReadBackExempt 里写明为什么不回读 —— 回读是 Set 被 NGX 静默丢弃时**唯一**的发现手段
    //   （Ffx12CameraNear：名字看着合理、NGX 未定义、Set 被直接丢弃），漏一个写入点就等于那一格
    //   永远没人查。
    //   两侧名字空间不同，判定口径**写死**（照字面拿 token 去比回读集合会把 8 条豁免全判成未覆盖）：
    //     · typed: / tex: 取**裸表项名**（kParamXxx）与回读集合比；
    //     · macro: / call: 只查豁免表 —— 宏后缀、以及「一次调用写 6 个 key」都不在 get_typed 的
    //       表项名空间里，硬比必然假红。
    std::set<std::string> readback;
    {
        const std::regex re_diag_def("^static void diag_check_create_params\\(");
        // 2026-12-05（对照审核实测）：回读解析与 T-15 的 get_typed_re（:3092-3094）**逐字同源**，
        //   改一处必须改两处 —— 不同源会让同一处写法改动出现 T-15 绿 / T-16 红的矛盾。
        //   旧正则写死 ngxguard:: 前缀、且不要求后面跟着调用：前者是**假红**（换个写法就红，报文
        //   还误导成「代码没回读」），后者是**假绿**（函数体内任意一处文本提及也算已回读）。
        //   ★ 残余（本次未根除）：剥注释器保留字符串内容 ⇒ 字符串字面量里的调用形状仍算「已回读」；
        //     要根除得让它同时抹掉字符串内容，那会动到所有判据共用的基础设施（不在本次范围）。
        const std::regex re_diag_get(
            "(?:ngxguard::)?get_typed\\s*<\\s*(?:ngxguard::)?(kParam[A-Za-z0-9_]+)\\s*>\\s*\\("
            "\\s*[A-Za-z_][A-Za-z0-9_]*\\s*,");
        size_t dd = 0;
        size_t dd_hits = 0;
        for (size_t i = 0; i < back.size(); ++i)
        {
            if (line_matches(trim_copy(back[i]), re_diag_def))
            {
                ++dd_hits;
                dd = i;
            }
        }
        Span dspan;
        if (dd_hits != 1 || !block_span(back, dd, dspan))
        {
            c.bad("T-16", "diag_check_create_params 定义行命中 " + std::to_string(dd_hits) +
                              " 行（要求恰好 1 行）或函数体定位失败 ⇒ 回读集合读不到，按 fail-closed"
                              " 报红（不许「读不到 ⇒ 0 处 ⇒ 恰好覆盖」）");
            ok = false;
        }
        else
        {
            for (size_t i = dspan.begin; i <= dspan.end; ++i)
                collect_group1(back[i], re_diag_get, readback);
            // 正对照 ①：回读集合塌成空/个位数时「覆盖」反而更容易成立，必须报红。
            if (readback.size() < 3)
            {
                c.bad("T-16", "diag_check_create_params 区间内只解析到 " +
                                  std::to_string(readback.size()) +
                                  " 处 get_typed（< 3 ⇒ 作用域或正则失效，判据无法变红）");
                ok = false;
            }
            // 正对照 ②：回读项必须对得上某个 typed: 写入点（防回读集合漂移到无关表项后仍然「覆盖」）。
            for (const std::string &rb : readback)
            {
                if (site_set.count("typed:" + rb) == 0)
                {
                    c.bad("T-16", "回读项 " + rb +
                                      " 在 create_feature 里没有对应的 typed: 写入点（回读集合已漂移）");
                    ok = false;
                }
            }
            std::set<std::string> rb_exempt;
            for (const ReadBackExemptRow &r : kReadBackExempt)
                rb_exempt.insert(r.token);
            // 裸名派生（腿 i 的「漏项」与「豁免 ∩ 回读」两处判定共用这一份，别再抄第二份）：
            //   typed: / tex: 去掉前缀后与回读集合比；macro: / call: 不在 get_typed 的表项名空间里，
            //   原样返回（永远比不中，只由豁免表登记）。
            auto bare_site_name = [](const std::string &t)
            {
                if (t.compare(0, 6, "typed:") == 0 || t.compare(0, 4, "tex:") == 0)
                    return t.substr(t.find(':') + 1);
                return t;
            };
            // 漏项：既没回读也不在豁免表 ⇒ 一条一报。
            for (const std::string &t : site_set)
            {
                const std::string name = bare_site_name(t);
                if (readback.count(name) == 0 && rb_exempt.count(t) == 0)
                {
                    c.bad("T-16", "写入点既没有回读也没有豁免理由: " + t +
                                      "（要么补回读，要么在 kReadBackExempt 里写明为什么不回读）");
                    ok = false;
                }
            }
            // 反向：豁免表里的 token 必须真的出现在写入点里（防豁免表腐烂后留着死条目）。
            for (const ReadBackExemptRow &r : kReadBackExempt)
            {
                if (site_set.count(r.token) == 0)
                {
                    c.bad("T-16", "回读豁免表登记了 " + std::string(r.token) +
                                      "，但 create_feature 函数体里没有这个写入点");
                    ok = false;
                    // 2026-12-05 订正（原注释写的理由不成立，两轮审核实测指出）：下面的新判定要求
                    //   token **在** site_set 里，与本分支（token 不在 site_set）互斥 ⇒ 本 continue
                    //   跳不到它；它只挡「死条目 ∩ 已回读」这种非合法形态，避免同一缺陷出两条报文。
                    continue;
                }
                // 2026-12-05（对照审核实测）：豁免行不得指向**已经被回读**的表项 ——
                //   否则它是一张永久的「不回读许可证」：今天多写一行没人管，将来把回读删掉也没人管
                //   （上面那条短路的反面：没被回读才看豁免，被回读之后豁免表根本不参与判定）。
                if (readback.count(bare_site_name(r.token)) != 0)
                {
                    c.bad("T-16", "回读豁免表登记了 " + std::string(r.token) +
                                      "，但它已经被回读 ⇒ 删掉这条豁免（否则将来删回读也不会红）");
                    ok = false;
                }
            }
        }
    }

    // e / f / g 需要 F1（结构体 key 字段集）。解析失败（定义行/结束行缺失）已经 bad 过一条，
    //   这里继续跑 e/f/g 会再报若干条 —— 属 normal 方向的 fail-closed，不清洗。
    std::set<std::string> f1;
    if (!extract_key_fields(h, f1, "T-16", c))
        ok = false;

    // e 映射指向的字段必须真实存在。
    for (const KeyMapRow &r : kCreateSetKeyMap)
    {
        if (f1.count(r.key_field) == 0)
        {
            c.bad("T-16", "映射条目 " + std::string(r.token) + " 指向的 key 字段不存在于结构体: " +
                              r.key_field);
            ok = false;
        }
    }

    // f 结构体每个字段必须有来源。
    std::set<std::string> key_sources;
    for (const KeyMapRow &r : kCreateSetKeyMap)
        key_sources.insert(r.key_field);
    std::set<std::string> field_exempt;
    for (const KeyFieldExemptRow &r : kKeyFieldExempt)
        field_exempt.insert(r.field);
    for (const std::string &f : f1)
    {
        if (key_sources.count(f) == 0 && field_exempt.count(f) == 0)
        {
            c.bad("T-16", "结构体 key 字段 " + f +
                              " 没有来源（既没有写入点映射它，也不在 key 字段豁免表里）");
            ok = false;
        }
    }

    // g 字段数基线。
    if (f1.size() != kKeyFieldCount)
    {
        c.bad("T-16", "|F1|=" + std::to_string(f1.size()) + "，期望 " +
                          std::to_string(kKeyFieldCount) +
                          "（结构体字段数基线；加/删字段必须同步 kKeyFieldCount）");
        ok = false;
    }

    c.note("[T-16] 写入点 " + std::to_string(sites.size()) + " 处（映射 " +
           std::to_string(kCreateSetKeyMapCount) + " / 豁免 " +
           std::to_string(kCreateSetExemptCount) + "）| 回读 " + std::to_string(readback.size()) +
           " 处 / 写入点 " + std::to_string(sites.size()) + " 处 / 豁免 " +
           std::to_string(kReadBackExemptCount) + " 条 | key 字段 " + std::to_string(f1.size()) +
           " 个");
    return ok;
}

// ===========================================================================
// 十六、T-17：5a 的 6 段拆分结构（2026-12-04）
//
// 背景：ensure_init 从 764 行拆成 6 个顶层函数 + 6 个叶子 helper。行为等价只能靠实机冷启动
//   golden 日志证明（SDS §6）；这里钉住「结构没有悄悄退化」—— 这三类退化都能编译、也能让
//   全部行为单测全绿，却让现场的观测形状无声改变：
//     ① 把两段合并回去（签名少一个）⇒ 冷启动分段对账再也做不了；
//     ② 把 F3 的唯一日志搬走 / 在 F3 里加早退 ⇒ 「每次 ensure_init 恰好一条 feature_req 行」失效；
//     ③ 把 observe_proxy / observe_raw_str 塞进 if ⇒ 原文的无条件观测变成有条件（行为变了）。
//
// 判据（全部扫 NgxBackend.cpp 剥注释后的文本；行号会腐烂，只认签名与文本形态）：
//   a. 6 个顶层函数签名各**恰好 1 行**（^static (bool|void|PreludeResult) ensure_init_<name>\(）
//      ⇒ 合并 / 改名 / 写两份声明都会红；
//   b. 行数上限：wrapper（含签名与花括号）≤80；F3 代码行 ≤80；其余 5 个顶层函数代码行 ≤200；
//      6 个叶子 helper 代码行 ≤60（代码行 = 剥注释后非空行）；
//   c. F3 内 log_ngx_error 恰 1 处、return 恰 1 处且是最后一条语句
//      （结构不变式：唯一无条件日志 + 无早退 —— 原文 2596–2624 的注释 + 2632–2637 的日志就是这条）；
//   d. observe_proxy(obs, ctx.hit); 与 observe_raw_str(obs); 在 F3 内各恰好 1 行、且以**恰好 4 空格**
//      缩进（= 顶层语句；塞进 if 会变 8 空格 ⇒ 红）。
//
// fail-closed：签名找不到 / 函数体定位不到 / 计数为 0 ⇒ 红（绝不「0 命中 ⇒ 通过」）。
// 负例（--selfcheck 的 N28–N34，各自只打红本条）：
//   N28 ensure_init_publish 的签名**改名**成 ensure_init_publish2 → a（6 个签名只剩 5 个）
//   N29 wrapper 的 InitContext ctx; 后插 70 行注释 → b（27+70 > 80）
//   N30 把 F3 的 log_ngx_error 整段搬进 observe_raw_str → c（F3 内日志 0 处）
//   N31 把 observe_proxy 包进 if (ctx.obs.ok == 1) { ... } → d（缩进变 8）
//   N32 在 observe_proxy 前插一行 if (ctx.obs.ok == 1)（**无花括号**）→ d（语句体，缩进仍是 4）
//   N33 在 observe_proxy 前插一行 do（**无花括号**）→ d（do 的循环体）
//   N34 在 observe_proxy 前插一行 switch (ctx.obs.ok)（**无花括号**）→ d（switch 的语句体）
//
// 已知边界（如实登记，不夸大）：本判据只认「这 6 个名字 + 行数上限 + F3 的日志/return/两处调用形态」，
//   不证明各段职责正确、也不证明拆分前后行为等价 —— 后者只能靠冷启动 golden 日志。
// ===========================================================================
bool check_t17(const Sources &src, Ctx &c)
{
    bool ok = true;
    const std::vector<std::string> &back = src.stripped[F_BACKEND];

    // 剥注释后的「代码行」：非空行。（strip_comments 已把注释行变成空行/空白行。）
    auto code_lines = [&](size_t b, size_t e) {
        size_t n = 0;
        for (size_t i = b; i <= e && i < back.size(); ++i)
        {
            if (!is_blank(back[i]))
                ++n;
        }
        return n;
    };
    // 定位「^static <ret> <name>(」签名行 + 函数体（列 0 的 }）。命中 != 1 ⇒ 红（fail-closed）。
    auto locate = [&](const char *name, Span &span) -> bool {
        const std::regex re(std::string("^static (bool|void|PreludeResult) ") + name + "\\(");
        size_t hits = 0;
        size_t begin = 0;
        for (size_t i = 0; i < back.size(); ++i)
        {
            if (line_matches(trim_copy(back[i]), re))
            {
                ++hits;
                begin = i;
            }
        }
        if (hits != 1)
        {
            c.bad("T-17", std::string(name) + " 的签名行命中 " + std::to_string(hits) +
                              " 行（要求恰好 1 行；合并/改名/重复声明都必须红）");
            return false;
        }
        if (!block_span(back, begin, span))
        {
            c.bad("T-17", std::string(name) + " 的函数体没有找到列 0 的右花括号");
            return false;
        }
        return true;
    };

    // ---- a 腿：6 个顶层函数签名各恰好 1 行 ----
    const char *const kTop[] = {"ensure_init_prelude", "ensure_init_prepare", "ensure_init_observe_feature_req",
                                "ensure_init_admission", "ensure_init_call_vendor", "ensure_init_publish"};
    Span span[6] = {};
    for (int i = 0; i < 6; ++i)
    {
        if (!locate(kTop[i], span[i]))
            ok = false;
    }
    const Span f3 = span[2];
    const bool f3_ok = f3.valid;

    // ---- b 腿：行数上限 ----
    // wrapper 单独处理（它不叫 ensure_init_<name>）。
    {
        const std::regex re_wrap("^static bool ensure_init\\(ID3D11Device \\*dev\\)$");
        size_t hits = 0;
        size_t begin = 0;
        for (size_t i = 0; i < back.size(); ++i)
        {
            if (line_matches(trim_copy(back[i]), re_wrap))
            {
                ++hits;
                begin = i;
            }
        }
        Span ws;
        if (hits != 1 || !block_span(back, begin, ws))
        {
            c.bad("T-17", "wrapper ensure_init 的签名/函数体定位失败（签名命中 " + std::to_string(hits) + " 行）");
            ok = false;
        }
        else
        {
            const size_t total = ws.end - ws.begin + 1;
            if (total > 80)
            {
                c.bad("T-17", "wrapper ensure_init 共 " + std::to_string(total) +
                                  " 行（含签名与花括号），超过 80 行上限 —— 拆分被退化回大函数了");
                ok = false;
            }
            else
            {
                c.note("[T-17] wrapper ensure_init = " + std::to_string(total) + " 行（上限 80）");
            }
        }
    }
    if (f3_ok)
    {
        const size_t n = code_lines(f3.begin, f3.end);
        if (n > 80)
        {
            c.bad("T-17", "F3 ensure_init_observe_feature_req 代码行 " + std::to_string(n) + " 行 > 80");
            ok = false;
        }
        else
        {
            c.note("[T-17] F3 代码行 = " + std::to_string(n) + "（上限 80）");
        }
    }
    for (int i = 0; i < 6; ++i)
    {
        if (!span[i].valid)
            continue;
        const size_t n = code_lines(span[i].begin, span[i].end);
        const size_t limit = (i == 2) ? 80 : 200;
        if (n > limit)
        {
            c.bad("T-17", std::string(kTop[i]) + " 代码行 " + std::to_string(n) + " > " + std::to_string(limit));
            ok = false;
        }
    }
    const char *const kHelper[] = {"observe_pci",        "observe_success_scalars", "observe_flags",
                                   "observe_min_os",     "observe_proxy",           "observe_raw_str"};
    for (int i = 0; i < 6; ++i)
    {
        Span hs;
        if (!locate(kHelper[i], hs))
        {
            ok = false;
            continue;
        }
        const size_t n = code_lines(hs.begin, hs.end);
        if (n > 60)
        {
            c.bad("T-17", std::string(kHelper[i]) + " 代码行 " + std::to_string(n) + " > 60（helper 上限）");
            ok = false;
        }
    }

    // ---- c 腿：F3 的唯一日志 + 唯一末尾 return ----
    if (f3_ok)
    {
        size_t log_hits = 0;
        size_t ret_hits = 0;
        size_t ret_at = 0;
        for (size_t i = f3.begin; i <= f3.end; ++i)
        {
            if (has(back[i], "log_ngx_error"))
                ++log_hits;
            const std::string t = trim_copy(back[i]);
            if (t.rfind("return", 0) == 0 && (t.size() == 7 || t[6] == ' ' || t[6] == ';'))
            {
                ++ret_hits;
                ret_at = i;
            }
        }
        if (log_hits != 1)
        {
            c.bad("T-17", "F3 内 log_ngx_error 命中 " + std::to_string(log_hits) +
                              " 处（要求恰好 1 处：本段唯一的无条件日志）");
            ok = false;
        }
        if (ret_hits != 1)
        {
            c.bad("T-17", "F3 内 return 命中 " + std::to_string(ret_hits) + " 处（要求恰好 1 处且无早退）");
            ok = false;
        }
        else
        {
            size_t last = f3.end - 1;   // f3.end 是列的收尾 `}`，不参与"最后一条语句"比较
            for (size_t i = f3.end - 1; i > f3.begin; --i)
            {
                if (!is_blank(back[i]))
                {
                    last = i;
                    break;
                }
            }
            if (ret_at != last)
            {
                c.bad("T-17", "F3 的 return 不是最后一条语句（return 在第 " + std::to_string(ret_at + 1) +
                                  " 行、最后一条非空语句在第 " + std::to_string(last + 1) + " 行）");
                ok = false;
            }
        }
    }

    // ---- d 腿：observe_proxy / observe_raw_str 必须是 F3 的顶层（4 空格）调用 ----
    // ★ 2026-12-04（代码审核指出 d 腿有洞）：只判缩进会被**无花括号 if** 骗过：
    //       if (ctx.obs.ok == 1)
    //           observe_proxy(obs, ctx.hit);     ← 4 空格，但它是 if 的语句体（行数也不变）
    //   故本条判四件事：① 恰好 1 行；② trim 后**整行就是调用**（同行带 if 前缀 ⇒ 红）；
    //   ③ 缩进恰好 4 空格（带花括号的形态：4 → 8）；④ 上一条语句头不是 if/else/while/for/do/switch
    //   （无花括号 if 的语句体 ⇒ 红）。
    if (f3_ok)
    {
        // 语句头定位：从第 i 行向前跳过**续行**（上一行以 && || , ( 结尾，或本行以 && || ) 开头），
        //   返回该语句的第一行下标。多行条件 `if (a &&\n b)` 也能回到 if 那一行。
        auto statement_head = [&](size_t i) {
            size_t head = i;
            while (head > f3.begin)
            {
                const std::string prev_text = trim_copy(back[head - 1]);
                const std::string cur_text = trim_copy(back[head]);
                if (prev_text.empty())
                    break;
                const char pt = prev_text[prev_text.size() - 1];
                const bool prev_cont = (pt == '&' || pt == '|' || pt == ',' || pt == '(');
                const bool cur_cont = (cur_text.rfind("&&", 0) == 0 || cur_text.rfind("||", 0) == 0 ||
                                       cur_text.rfind(")", 0) == 0);
                if (!prev_cont && !cur_cont)
                    break;
                --head;
            }
            return head;
        };
        // 该行是否以 if / else / while / for / do / switch 开头（关键字后必须是空格 / ( / 行尾，
        //   避免 ifdef / for_each 误命中）。
        // ★ 2026-12-04（R2 复核实测的盲区）：`do` / `switch (x)` 都能**不带花括号**直接引一条语句体，
        //   所以它们和 if/while/for 属同一类假通过 —— 复核者用 `p_do`、`p_switch` 两个变体实测都不红。
        auto head_is_control = [&](size_t head) {
            const std::string h = trim_copy(back[head]);
            const char *const kKw[] = {"if", "else", "while", "for", "do", "switch"};
            for (int w = 0; w < 6; ++w)
            {
                const size_t n = std::strlen(kKw[w]);
                if (h.compare(0, n, kKw[w]) != 0)
                    continue;
                if (h.size() == n || h[n] == ' ' || h[n] == '(')
                    return true;
            }
            return false;
        };
        // 第 i 行之前最近的非空行（没有则返回 i 本身）。
        auto prev_code_line = [&](size_t i) {
            size_t p = i;
            while (p > f3.begin)
            {
                --p;
                if (!is_blank(back[p]))
                    return p;
            }
            return i;
        };
        const char *const kCalls[] = {"observe_proxy(obs, ctx.hit);", "observe_raw_str(obs);"};
        for (int k = 0; k < 2; ++k)
        {
            size_t hits = 0;
            bool indent_bad = false;
            bool inline_bad = false;
            bool ctrl_bad = false;
            for (size_t i = f3.begin; i <= f3.end; ++i)
            {
                if (!has(back[i], kCalls[k]))
                    continue;
                if (trim_copy(back[i]) != kCalls[k])
                {
                    inline_bad = true;   // 同一行里还有别的东西（if (x) call; / call; other;）
                    continue;
                }
                ++hits;
                if (back[i].size() < 5 || back[i].rfind("    ", 0) != 0 || back[i][4] == ' ')
                    indent_bad = true;
                const size_t prev = prev_code_line(i);
                if (prev != i)
                {
                    const size_t head = statement_head(prev);
                    const std::string head_text = trim_copy(back[head]);
                    // 语句头以 `;` 结尾 = 上一条语句本身已经完整（如 `if (x) call();`）⇒
                    //   它不是本行的条件头，否则会把「紧跟在单行 if 之后的顶层调用」误判成语句体。
                    const bool prev_complete =
                        (!head_text.empty() && head_text[head_text.size() - 1] == ';');
                    if (!prev_complete && head_is_control(head))
                        ctrl_bad = true;
                }
            }
            if (hits != 1 || indent_bad || inline_bad || ctrl_bad)
            {
                std::string why;
                if (indent_bad)
                    why += "、且缩进不是 4 空格（被塞进了 if/循环的花括号块）";
                if (inline_bad)
                    why += "、且有一行是「调用 + 别的东西」同行（如 if (x) call;）";
                if (ctrl_bad)
                    why += "、且它是 if/else/while/for/do/switch 的语句体（无花括号也算）";
                c.bad("T-17", std::string(kCalls[k]) + " 在 F3 内命中 " + std::to_string(hits) +
                                  " 行" + why + "（要求恰好 1 行顶层调用）");
                ok = false;
            }
        }
    }
    return ok;
}

// ===========================================================================
// 十七之二、T-19：5b 的 `dispatch` 步骤表化结构（2026-12-04）
//
// 背景：`dispatch` 从 883 行拆成 12 个 `static StepResult dispatch_step_*` + `static constexpr`
//   函数指针表 + 9 行驱动。行为等价只能靠实机 golden 日志证明（SDS_STAGE5B §10 的 V2/V3）；
//   这里钉住「结构没有悄悄退化」—— 下列退化都能编译、也能让全部行为单测全绿，却让步骤顺序 /
//   早退位置 / `#if` 归属无声改变：
//     · 把两个步骤合并回去（签名少一个 / 表少一项）；
//     · 交换表内两项（执行顺序变了）；
//     · 某一步的 `Stop` 改成 `Proceed`（失败被吞）；
//     · 驱动里塞业务语句（表被绕过）；
//     · 漏写 `c.dev.Reset();`（dev 引用拖过第 5~11 步）；
//     · 把 `#endif` 挪出函数（诊断段错位）。
//
// 判据（全部扫 NgxBackend.cpp 剥注释后的文本；行号会腐烂，只认签名 + `block_span`）：
//   a. 全文件 `dispatch_step_[a-z_]+` 恰好 24 次（12 定义 + 12 表项）；12 条签名各恰 1 行；
//      每条签名之后第一个非空行 == `{`；
//   b. 驱动区间（签名首行 → 列 0 的 `}`）内每个非空行必须匹配 8 条白名单正则之一，
//      且 `DispatchContext c` / `for (` / `if (fn(c)` / `return false;` / `return true;` 各恰 1 行；
//   c. 表内 12 项出现顺序与 kStepNames 全等；
//   d. 12 个步骤函数内 `return StepResult::Stop;`（**行前缀**，不能整行相等 —— 3 行带行尾注释）
//      合计 21，分布 1/4/1/1/1/1/0/2/1/3/2/4；驱动 0；
//   e. 表内每个名字恰 1 次、且集合 == 12 个签名名；
//   f. `struct DispatchContext` 内 `ComPtr<ID3D11Device> dev;` 恰 1 行；
//      范围内 `ctx->GetDevice(c.dev.ReleaseAndGetAddressOf());` 恰 1 行且落在 `dispatch_step_prologue` 内；
//      范围内 `GetDevice(` 恰 1 次（防未登记裸取）、`->Release(` 0 次（防双重释放）、`.Detach(` 0 次（防所有权泄漏）；
//   g. 范围内 8 个日志/探针/释放子串计数（剥注释后）：5 / 14 / 4 / 6 / 1 / 0 / 1 / 1
//      （2026-12-06 M-4b 将 dispatch_step_pool 的内联 release_crash 日志收拢进 release_feature_guarded；
//       2026-12-20 逐帧参数写入并入 set_frame_params_batch：NGX_VT_GUARD_LOG 17→1、set_tex< 5→0，
//       新增 set_frame_params_batch( 期望 1）
//   h. `#if` / `#endif` 各 10 处，且每对落在同一个步骤函数内；表与驱动内 0；
//   i. `c.dev.Reset();` 恰 1 处（`c.dev.Reset(` 1 次、`c.dev = nullptr;` 0 处），在 `dispatch_step_instance` 内
//      顶层 4 空格缩进、位于 `ensure_instance(` 之后、前一行以 `;` 结尾（防无花括号条件吞掉）、紧接 `c.inst = &g_inst;`。
//
// fail-closed：签名找不到 / 函数体定位不到 / 计数不符 ⇒ 红（绝不「0 命中 ⇒ 通过」）。
// 负例（--selfcheck 的 N35–N41，各自只打红本条）：
//   N35 表里删掉 dispatch_step_shaders 一项 → a / c / e
//   N36 表里交换 feature / shaders 两项 → c
//   N37 dispatch_step_shaders 的 Stop 改成 Proceed → d
//   N38 驱动里插一句 if (c.frame_count == 0) return false; → b
//   N39 dispatch_step_prologue 改成裸 GetDevice + c.dev = raw_dev（二次 AddRef 泄漏）→ f
//   N40 把 dispatch_step_zerocopy 内的 #endif 挪到函数外 → h
//   N41 删掉 dispatch_step_instance 里的 c.dev.Reset(); → i
//
// 已知边界（如实登记，不夸大）：本条只认结构与文本计数，不证明各步职责正确，
//   也不证明拆分前后行为等价 —— 后者只能靠实机 golden 日志。
// ===========================================================================
bool check_t19(const Sources &src, Ctx &c)
{
    bool ok = true;
    const std::vector<std::string> &raw = src.raw[F_BACKEND];
    const std::vector<std::string> &st = src.stripped[F_BACKEND];

    // ---- 定位：12 个步骤函数的区间 + 表 + 驱动（失败即 fail-closed，后续腿全部跳过）----
    Span spans[12] = {};
    bool spans_ok = true;
    for (int i = 0; i < 12; ++i)
    {
        std::string err;
        if (!step_span(raw, st, kStepNames[i], spans[i], err))
        {
            c.bad("T-19", err);
            ok = false;
            spans_ok = false;
        }
    }
    Span tbl;
    std::string tbl_err;
    const bool tbl_ok = table_span(st, tbl, tbl_err);
    if (!tbl_ok)
    {
        c.bad("T-19", tbl_err);
        ok = false;
    }
    Span drv;
    bool drv_ok = false;
    {
        const char *const kDrvSig = "bool dispatch(const ffx12::FrameInput &in, ID3D11DeviceContext *ctx,";
        size_t hits = 0;
        size_t begin = 0;
        for (size_t i = 0; i < st.size(); ++i)
        {
            if (trim_copy(st[i]) == kDrvSig)
            {
                ++hits;
                begin = i;
            }
        }
        if (hits != 1)
        {
            c.bad("T-19", std::string("dispatch 签名首行命中 ") + std::to_string(hits) + " 行（期望 1）");
            ok = false;
        }
        else if (!block_span(raw, begin, drv))
        {
            c.bad("T-19", "dispatch 体找不到列 0 的 }");
            ok = false;
        }
        else
        {
            drv_ok = true;
        }
    }

    // ---- a 腿：全文件 24 次出现；12 条签名各 1 行；签名后第一个非空行是 { ----
    {
        const std::regex re_name("dispatch_step_[a-z_]+");
        size_t occ = 0;
        for (const std::string &line : st)
        {
            for (std::sregex_iterator it(line.begin(), line.end(), re_name), end; it != end; ++it)
                ++occ;
        }
        if (occ != 24)
        {
            c.bad("T-19", "全文件 dispatch_step_ 出现 " + std::to_string(occ) +
                              " 次 / 期望 24 = 12 定义 + 12 表项（多出的即前置声明）");
            ok = false;
        }
    }
    for (int i = 0; i < 12; ++i)
    {
        if (!spans[i].valid)
            continue;
        size_t k = spans[i].begin + 1;
        while (k < st.size() && is_blank(st[k]))
            ++k;
        if (k >= st.size() || trim_copy(st[k]) != "{")
        {
            c.bad("T-19", std::string("dispatch_step_") + kStepNames[i] + " 签名之后第一个非空行不是 {");
            ok = false;
        }
    }

    // ---- b 腿：驱动必须只由 §7.4 的 8 条白名单语句组成 ----
    if (drv_ok)
    {
        static const char *const kDriverPatterns[] = {
            "^bool dispatch\\(const ffx12::FrameInput &in, ID3D11DeviceContext \\*ctx,$",
            "^\\s+std::uint64_t instance_key\\)$",
            "^\\{$",
            "^\\}$",
            "^\\s*DispatchContext c \\{ in, ctx, instance_key \\};$",
            "^\\s*for \\(const DispatchStepFn fn : kDispatchSteps\\)$",
            "^\\s*if \\(fn\\(c\\) == StepResult::Stop\\)$",
            "^\\s*return (false|true);$",
        };
        std::vector<std::regex> pats;
        for (const char *pat : kDriverPatterns)
            pats.emplace_back(pat);
        for (size_t j = drv.begin; j <= drv.end; ++j)
        {
            if (is_blank(st[j]))
                continue;
            bool hit = false;
            for (const std::regex &re : pats)
            {
                if (std::regex_search(st[j], re))
                {
                    hit = true;
                    break;
                }
            }
            if (!hit)
            {
                c.bad("T-19", "驱动第 " + std::to_string(j + 1) + " 行不在白名单内：[" + trim_copy(st[j]) + "]");
                ok = false;
            }
        }
        struct DriverCount
        {
            const char *re;
            int expect;
            const char *what;
        };
        static const DriverCount kDriverCounts[] = {
            {"^\\s*DispatchContext c \\{ in, ctx, instance_key \\};$", 1, "DispatchContext 构造"},
            {"^\\s*for \\(const DispatchStepFn fn : kDispatchSteps\\)$", 1, "for ( 行"},
            {"^\\s*if \\(fn\\(c\\) == StepResult::Stop\\)$", 1, "if (fn(c) 行"},
            {"^\\s*return false;$", 1, "return false; 行"},
            {"^\\s*return true;$", 1, "return true; 行"},
        };
        for (const DriverCount &dc : kDriverCounts)
        {
            const std::regex re(dc.re);
            size_t n = 0;
            for (size_t j = drv.begin; j <= drv.end; ++j)
            {
                if (std::regex_search(st[j], re))
                    ++n;
            }
            if (n != static_cast<size_t>(dc.expect))
            {
                c.bad("T-19", std::string(dc.what) + " " + std::to_string(n) + " 行（期望 " +
                                  std::to_string(dc.expect) + "）");
                ok = false;
            }
        }
    }

    // ---- c / e 腿：表内 12 项的顺序与集合 ----
    std::vector<std::string> tbl_names;
    if (tbl_ok)
    {
        const std::regex re_name("dispatch_step_[a-z_]+");
        for (size_t j = tbl.begin + 1; j < tbl.end; ++j)
        {
            for (std::sregex_iterator it(st[j].begin(), st[j].end(), re_name), end; it != end; ++it)
                tbl_names.push_back((*it)[0].str());
        }
        if (tbl_names.size() != 12)
        {
            c.bad("T-19", "表项 " + std::to_string(tbl_names.size()) + " 个（期望 12）");
            ok = false;
        }
        const size_t cmp_n = (tbl_names.size() < 12) ? tbl_names.size() : 12;
        for (size_t i = 0; i < cmp_n; ++i)
        {
            const std::string expect = std::string("dispatch_step_") + kStepNames[i];
            if (tbl_names[i] != expect)
            {
                c.bad("T-19", "表第 " + std::to_string(i + 1) + " 项 [" + tbl_names[i] + "] / 期望 [" + expect + "]");
                ok = false;
            }
        }
        std::set<std::string> seen;
        for (const std::string &t : tbl_names)
        {
            if (!seen.insert(t).second)
            {
                c.bad("T-19", "表内重名 [" + t + "]");
                ok = false;
            }
        }
        for (int i = 0; i < 12; ++i)
        {
            const std::string expect = std::string("dispatch_step_") + kStepNames[i];
            if (seen.find(expect) == seen.end())
            {
                c.bad("T-19", "表内缺少 [" + expect + "]");
                ok = false;
            }
        }
    }

    // ---- d 腿：21 处 Stop 的分布（必须用行前缀，整行相等只能数到 18；2026-12-19 PQ 编解码失败新增 2 处）----
    {
        const std::regex re_stop("^\\s*return StepResult::Stop;");
        const int kExpectPer[12] = {1, 4, 1, 1, 1, 1, 0, 2, 1, 3, 2, 4};
        size_t total = 0;
        for (int i = 0; i < 12; ++i)
        {
            size_t n = 0;
            if (spans[i].valid)
            {
                for (size_t j = spans[i].begin; j <= spans[i].end; ++j)
                {
                    if (std::regex_search(st[j], re_stop))
                        ++n;
                }
            }
            total += n;
            if (n != static_cast<size_t>(kExpectPer[i]))
            {
                c.bad("T-19", "第 " + std::to_string(i + 1) + " 个步骤 Stop 分布 " + std::to_string(n) +
                                  " / 期望 " + std::to_string(kExpectPer[i]));
                ok = false;
            }
        }
        if (total != 21)
        {
            c.bad("T-19", "12 个步骤函数内 return StepResult::Stop; 合计 " + std::to_string(total) +
                              " 处 / 期望 21");
            ok = false;
        }
        if (drv_ok)
        {
            size_t dn = 0;
            for (size_t j = drv.begin; j <= drv.end; ++j)
            {
                if (std::regex_search(st[j], re_stop))
                    ++dn;
            }
            if (dn != 0)
            {
                c.bad("T-19", "驱动体内 return StepResult::Stop; " + std::to_string(dn) + " 处 / 期望 0");
                ok = false;
            }
        }
    }

    // 以下腿都需要 12 个 span + 驱动区间都定位成功（否则属于「定位失败」而不是「内容不符」）
    if (spans_ok && drv_ok)
    {
        size_t group_begin = spans[0].begin;
        for (int i = 1; i < 12; ++i)
        {
            if (spans[i].begin < group_begin)
                group_begin = spans[i].begin;
        }
        const size_t group_end = drv.end;

        // ---- f 腿：ComPtr RAII 接管 + 无二次 AddRef + 零裸 Release / Detach ----
        {
            Span dc_span;
            std::string dc_err;
            if (!find_dispatch_context_span(st, dc_span, dc_err))
            {
                c.bad("T-19", dc_err);
                ok = false;
            }
            else
            {
                size_t dc_comptr = 0;
                for (size_t j = dc_span.begin; j <= dc_span.end; ++j)
                {
                    if (trim_copy(st[j]) == "ComPtr<ID3D11Device> dev;")
                        ++dc_comptr;
                }
                if (dc_comptr != 1)
                {
                    c.bad("T-19", "struct DispatchContext 内 ComPtr<ID3D11Device> dev; 实测 " +
                                      std::to_string(dc_comptr) + " 行 / 期望 1");
                    ok = false;
                }
            }

            std::vector<size_t> acq_lines;
            size_t getdev_calls = 0;
            size_t raw_releases = 0;
            size_t detaches = 0;
            for (size_t j = group_begin; j <= group_end; ++j)
            {
                if (trim_copy(st[j]) == "ctx->GetDevice(c.dev.ReleaseAndGetAddressOf());")
                    acq_lines.push_back(j);
                getdev_calls += occurrences(st[j], "GetDevice(");
                raw_releases += occurrences(st[j], "->Release(");
                detaches += occurrences(st[j], ".Detach(");
            }
            if (acq_lines.size() != 1)
            {
                c.bad("T-19", "ctx->GetDevice(c.dev.ReleaseAndGetAddressOf()); 实测 " +
                                  std::to_string(acq_lines.size()) + " 处 / 期望 1（防二次 AddRef）");
                ok = false;
            }
            else if (acq_lines[0] < spans[1].begin || acq_lines[0] > spans[1].end)
            {
                c.bad("T-19", "ctx->GetDevice(c.dev.ReleaseAndGetAddressOf()); 不在 dispatch_step_prologue 内");
                ok = false;
            }
            if (getdev_calls != 1)
            {
                c.bad("T-19", "范围内 GetDevice( 调用实测 " + std::to_string(getdev_calls) +
                                  " 处 / 期望 1");
                ok = false;
            }
            if (raw_releases != 0)
            {
                c.bad("T-19", "范围内 ->Release( 实测 " + std::to_string(raw_releases) +
                                  " 处 / 期望 0（ComPtr RAII 下严禁裸 Release）");
                ok = false;
            }
            if (detaches != 0)
            {
                c.bad("T-19", "范围内 .Detach( 实测 " + std::to_string(detaches) +
                                  " 处 / 期望 0（防所有权脱管泄漏）");
                ok = false;
            }
        }

        // ---- g 腿：8 个日志/探针/释放子串计数（M-4b 含 release_feature_guarded；2026-12-20 更新 2 项并增 1 项） ----
        {
            struct TokenCount
            {
                const char *token;
                int expect;
            };
            static const TokenCount kTokens[] = {
                {"log_ngx_core(", 5},  {"log_ngx_error(", 14}, {"log_gate_", 4},
                {"qpc_us(", 6},        {"NGX_VT_GUARD_LOG", 1}, {"set_tex<", 0},
                {"set_frame_params_batch(", 1}, {"release_feature_guarded(", 1},
            };
            for (const TokenCount &tc : kTokens)
            {
                size_t n = 0;
                for (size_t j = group_begin; j <= group_end; ++j)
                    n += occurrences(st[j], tc.token);
                if (n != static_cast<size_t>(tc.expect))
                {
                    c.bad("T-19", std::string("[") + tc.token + "] 实测 " + std::to_string(n) +
                                      " 处 / 期望 " + std::to_string(tc.expect));
                    ok = false;
                }
            }
        }

        // ---- h 腿：#if / #endif 压栈弹栈，每对必须落在同一个步骤函数内 ----
        {
            struct IfFrame
            {
                size_t line;
                int span;
            };
            std::vector<IfFrame> stack;
            const std::regex re_if("^#if\\b");
            const std::regex re_endif("^#endif\\b");
            size_t n_if = 0;
            size_t n_endif = 0;
            for (size_t j = group_begin; j <= group_end; ++j)
            {
                int span_id = -1;
                for (int i = 0; i < 12; ++i)
                {
                    if (j >= spans[i].begin && j <= spans[i].end)
                    {
                        span_id = i;
                        break;
                    }
                }
                if (std::regex_search(st[j], re_if))
                {
                    ++n_if;
                    stack.push_back(IfFrame { j, span_id });
                }
                else if (std::regex_search(st[j], re_endif))
                {
                    ++n_endif;
                    if (stack.empty())
                    {
                        c.bad("T-19", "第 " + std::to_string(j + 1) + " 行 #endif 没有配对");
                        ok = false;
                        continue;
                    }
                    const IfFrame open = stack.back();
                    stack.pop_back();
                    if (open.span != span_id)
                    {
                        c.bad("T-19", "#if 第 " + std::to_string(open.line + 1) + " 行(step=" +
                                          std::to_string(open.span) + ") 与 #endif 第 " + std::to_string(j + 1) +
                                          " 行(step=" + std::to_string(span_id) + ") 不落在同一函数");
                        ok = false;
                    }
                    else if (span_id < 0)
                    {
                        c.bad("T-19", "#if/#endif 第 " + std::to_string(j + 1) + " 行落在步骤函数之外（表 / 驱动 / 函数外）");
                        ok = false;
                    }
                }
            }
            if (!stack.empty())
            {
                c.bad("T-19", "#if 栈未清空：剩 " + std::to_string(stack.size()) + " 个");
                ok = false;
            }
            if (n_if != 10)
            {
                c.bad("T-19", "#if " + std::to_string(n_if) + " 处 / 期望 10");
                ok = false;
            }
            if (n_endif != 10)
            {
                c.bad("T-19", "#endif " + std::to_string(n_endif) + " 处 / 期望 10");
                ok = false;
            }
            if (tbl_ok)
            {
                for (size_t j = tbl.begin; j <= tbl.end; ++j)
                {
                    if (std::regex_search(st[j], re_if) || std::regex_search(st[j], re_endif))
                    {
                        c.bad("T-19", "表 span 内出现 #if/#endif（第 " + std::to_string(j + 1) + " 行）");
                        ok = false;
                    }
                }
            }
            for (size_t j = drv.begin; j <= drv.end; ++j)
            {
                if (std::regex_search(st[j], re_if) || std::regex_search(st[j], re_endif))
                {
                    c.bad("T-19", "驱动 span 内出现 #if/#endif（第 " + std::to_string(j + 1) + " 行）");
                    ok = false;
                }
            }
        }

        // ---- i 腿：c.dev.Reset(); 恰 1 处，在 dispatch_step_instance 内无条件早释（紧跟 ensure_instance 之后、紧接 c.inst = &g_inst;） ----
        {
            std::vector<size_t> rst_lines;
            size_t rst_calls = 0;
            size_t old_null = 0;
            for (size_t j = group_begin; j <= group_end; ++j)
            {
                if (trim_copy(st[j]) == "c.dev.Reset();")
                    rst_lines.push_back(j);
                rst_calls += occurrences(st[j], "c.dev.Reset(");
                old_null += occurrences(st[j], "c.dev = nullptr;");
            }
            if (old_null != 0)
            {
                c.bad("T-19", "范围内残留 c.dev = nullptr; " + std::to_string(old_null) + " 处 / 期望 0");
                ok = false;
            }
            if (rst_calls != 1 || rst_lines.size() != 1)
            {
                c.bad("T-19", "c.dev.Reset() 出现 " + std::to_string(rst_calls) + " 次 / 整行 " +
                                  std::to_string(rst_lines.size()) + " 处（期望均 1）");
                ok = false;
            }
            else
            {
                const size_t r = rst_lines[0];
                if (r < spans[4].begin || r > spans[4].end)
                {
                    c.bad("T-19", "c.dev.Reset(); 不在 dispatch_step_instance 内");
                    ok = false;
                }
                else
                {
                    size_t ens_calls = 0;
                    size_t ens_line = 0;
                    for (size_t j = spans[4].begin; j <= spans[4].end; ++j)
                    {
                        const size_t n = occurrences(st[j], "ensure_instance(");
                        if (n > 0)
                        {
                            ens_calls += n;
                            ens_line = j;
                        }
                    }
                    if (ens_calls != 1 || ens_line >= r)
                    {
                        c.bad("T-19", "dispatch_step_instance 内 ensure_instance( 计数 " +
                                          std::to_string(ens_calls) + " 且必须在 c.dev.Reset(); 之前");
                        ok = false;
                    }
                    if (st[r].rfind("    ", 0) != 0 || st[r].size() <= 4 || st[r][4] == ' ')
                    {
                        c.bad("T-19", "c.dev.Reset(); 不是顶层 4 空格缩进（防被包进条件分支）");
                        ok = false;
                    }
                    size_t p = r;
                    while (p > spans[4].begin && is_blank(st[p - 1]))
                        --p;
                    const std::string prev_t = (p > spans[4].begin) ? trim_copy(st[p - 1]) : std::string();
                    if (prev_t.empty() || prev_t.back() != ';')
                    {
                        c.bad("T-19", "c.dev.Reset(); 上一非空行不以 ; 结尾（防无花括号条件吞掉）");
                        ok = false;
                    }
                    size_t q = r + 1;
                    while (q <= spans[4].end && is_blank(st[q]))
                        ++q;
                    if (q > spans[4].end || trim_copy(st[q]) != "c.inst = &g_inst;")
                    {
                        c.bad("T-19", "c.dev.Reset(); 下一非空行不是 c.inst = &g_inst;");
                        ok = false;
                    }
                }
            }
        }
    }
    return ok;
}

// ===========================================================================
// 十七、串起 19 条判据
// ===========================================================================
constexpr int kCheckCount = 19;
const char *kCheckNames[] = {"T-0", "T-1", "T-2", "T-3", "T-4", "T-5", "T-6",
                                        "T-7", "T-8", "T-9", "T-10", "T-11", "T-12", "T-13",
                                        "T-14", "T-15", "T-16", "T-17", "T-19"};

static_assert(sizeof(kCheckNames) / sizeof(kCheckNames[0]) == kCheckCount,
              "kCheckNames 的元素个数必须等于 kCheckCount");

struct RunOutcome
{
    bool pass[kCheckCount];
    bool assigned[kCheckCount];
};

RunOutcome run_checks(const Sources &src, Ctx &c)
{
    RunOutcome out{};
    auto record = [&out](int i, bool value)
    {
        out.pass[i] = value;
        out.assigned[i] = true;
    };
    record(0, check_t0(c));
    record(1, check_t1(src, c));
    record(2, check_t2(src, c));
    record(3, check_t3(src, c));
    record(4, check_t4(src, c));
    record(5, check_t5(src, c));
    record(6, check_t6(src, c));
    record(7, check_t7(src, c));
    record(8, check_t8(src, default_marker_counts(), c));
    record(9, check_t9(src, c));
    record(10, check_t10(src, c));
    record(11, check_t11(src, c));
    record(12, check_t12(src, c));
    record(13, check_t13(src, c));
    record(14, check_t14(src, c));
    record(15, check_t15(src, c));
    record(16, check_t16(src, c));
    record(17, check_t17(src, c));
    record(18, check_t19(src, c));
    return out;
}

int mask_of(const RunOutcome &out)
{
    int mask = 0;
    for (int i = 0; i < kCheckCount; ++i)
    {
        if (!out.assigned[i] || !out.pass[i])
            mask |= (1 << i);
    }
    return mask;
}

std::string mask_to_names(int mask)
{
    std::string s;
    for (int i = 0; i < kCheckCount; ++i)
    {
        if ((mask & (1 << i)) == 0)
            continue;
        if (!s.empty())
            s += " ";
        s += kCheckNames[i];
    }
    return s.empty() ? std::string("<全绿>") : s;
}

// ===========================================================================
// 十八、内存变异：46 个自证负例
//
// 每个变异只改**内存里的副本**（不写盘），施加后重跑全部 19 条判据，断言变红集合**恰好等于**
// 期望集合。期望集合写死的理由：一个变异若顺带让别的判据变红，说明判据之间耦合了，
// 那是比「判据不红」更难发现的问题（改一处源码、一堆判据同时响 ⇒ 失败信息失去定位能力）。
//
// 期望变红集合（其余 18 条必须保持绿）：
//   N1 删一条观测宏              -> T-1 T-2   （配对率 -1，观测宏总数必然 -1）
//   N2 删 create_feature Color 观测宏 -> T-2 T-15    （C 的配对率破，B 也 -1 ⇒ 同一判据；T-15 的 tex
//                                               覆盖闸门 4→3）
//   N3 常量换成字面量 10         -> T-3
//   N4 文件末尾追加 raw == 4     -> T-4       （其余扫描类判据保持绿）
//   N5 调用点去掉模块前缀        -> T-5
//   N6 再定义一份同名函数        -> T-5
//   N7 结构体加一个字段          -> T-6 T-16  （T-6：六处字段集不等；T-16：新字段无来源 + 计数 11≠10）
//   N8 调用点实参对调            -> T-7
//   N9 注入本地 NgxProviderMode 副本 -> T-9
//   N10 main 里注释掉一个用例    -> T-10
//   N11 失败返回改成 return 0    -> T-11
//   N12 定义侧形参对调           -> T-7       （其余扫描类判据保持绿）
//   N13 结构体加一个 uint64 字段  -> T-6 T-16  （类型不在早期白名单里：N7 抓得到 bool zc，
//                                                N13 抓的是 std::uint64_t zc_probe —— 后者就是
//                                                早期「封闭类型白名单」漏掉的形态；T-16 同 N7）
//   N14 发射点 exchange 改 store -> T-12      （日志会从「首次一行」变成「每走一次一行」；T-8 只禁
//                                                「减少」⇒ T-8…T-11 全绿，只有 T-12 会红 —— 这正是
//                                                T-12 存在的理由）
//   N15 删闸门 g_let_go_released   -> T-13      （c 腿；e 的八行体也断在第 4 个非空行）
//   N16 紧跟调用行多复制一行       -> T-13      （a 腿；b 的块内计数变 2、c 的窗口计数变 2，e 的八行体也断在第 6 个非空行）
//   N17 归还调用挪到 return 之后   -> T-13      （b 腿；紧邻才不会连带打红 c，但 e 的八行体仍断在第 5 个非空行）
//   N18 删 if (!g_let_go_released) -> T-13      （e 腿；a/b/c/d/f 仍全绿）
//   N19 删内层 { 一行              -> T-13      （e 腿：八行体从第 1 个非空行就断）
//   N20 DispatchContext::dev 退回裸指针 -> T-13 T-19 （f 腿；a/b/c/d/e 仍全绿。T-19 腿 f 也检查 ComPtr）
//   N21 后端插入一处 quality_from_ratio 调用 -> T-14  （c 腿：后端剥注释后该名字 1 次）
//   N22 .h 把 perf_quality_for_create 的声明换成定义 -> T-14  （a 腿：.h 定义 1 处；b 腿：.h 声明 0 处）
//   N23 批量 set_raw_checked<kParamColor> 改 kParamDepth（cur_key 不动） -> T-15
//   N24 第 4 个 scope 文件里注释掉一个用例调用 -> T-10
//   N25 create_feature 里插入未登记的写入点    -> T-16      （b 腿：总数 14≠13；c 腿：token 未登记）
//   N26 key 字段各处一致改名                   -> T-16      （e 腿：映射指向的字段不存在；f 腿：新名无来源。
//                                                            T-6 的字段集仍相等 ⇒ T-6 绿，这正是 T-16 存在的理由）
//   N27 create_feature 内 Width 那一对换成 Height -> T-16   （d′ 腿：已登记的 typed:kParamWidth 不再出现；
//                                                            总数仍 13、token 仍合法 ⇒ b/c 绿，只有 d′ 红）
//   N28 ensure_init_publish 签名改名 ensure_init_publish2  -> T-17  （a 腿：6 个签名只剩 5 个；函数体一字不动）
//   N29 wrapper 里插 70 行注释                            -> T-17  （b 腿：27+70=97 > 80）
//   N30 F3 的 log_ngx_error 整段搬进 observe_raw_str       -> T-17  （c 腿：F3 内日志 0 处；只移动不删除）
//   N31 observe_proxy 包进 if (ctx.obs.ok == 1) { ... }    -> T-17  （d 腿：缩进 4 → 8，不再是顶层语句）
//   N32 observe_proxy 前插一行 if (ctx.obs.ok == 1)         -> T-17  （d 腿：无花括号语句体，缩进仍是 4 ——
//                                                                    审核者报的「无花括号 if」假通过形态）
//   N33 observe_proxy 前插一行 do                           -> T-17  （d 腿：do 的循环体，缩进仍是 4 ——
//                                                                    R2 复核实测的关键字盲区 p_do）
//   N34 observe_proxy 前插一行 switch (ctx.obs.ok)          -> T-17  （d 腿：switch 的语句体，缩进仍是 4 ——
//                                                                    R2 复核实测的关键字盲区 p_switch）
//   N45 删 dispatch 批量调用后的观测宏 -> T-1 T-2 T-19 （批量调用未配对，B -1，T-19 守卫宏 1→0）
//   N46 NgxParamGuard.h 批量曝光项退回裸 param->Set -> T-15 （batch_sites / 键名通道 17→16）
// ===========================================================================
constexpr int kMutationCount = 46;

bool find_unique_line(const std::vector<std::string> &lines, const char *needle, const char *prev_needle,
                      size_t &idx, std::string &err)
{
    std::vector<size_t> hits;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (!has(lines[i], needle))
            continue;
        if (prev_needle != nullptr && (i == 0 || !has(lines[i - 1], prev_needle)))
            continue;
        hits.push_back(i);
    }
    if (hits.size() != 1)
    {
        err = "变异锚点不唯一：\"" + std::string(needle) + "\" 命中 " + std::to_string(hits.size()) +
              " 行（要求恰好 1 行）";
        return false;
    }
    idx = hits[0];
    return true;
}

bool replace_in_line(std::vector<std::string> &lines, const char *needle, const char *prev_needle,
                     const char *from, const char *to, std::string &err)
{
    size_t idx = 0;
    if (!find_unique_line(lines, needle, prev_needle, idx, err))
        return false;
    const size_t pos = lines[idx].find(from);
    if (pos == std::string::npos)
    {
        err = "变异锚点行里找不到待替换文本: " + std::string(from);
        return false;
    }
    lines[idx].replace(pos, std::strlen(from), to);
    return true;
}

// 定位 struct CreateFeatureInputKey 的定义行与结束的 `};`（N26 与 selfcheck 8b 共用）。
// ★ 不能用 block_span()：它要求 `lines[j][0] == '}'` 且 `trim_copy(lines[j]) == "}"`；NgxParamMap.h
//   唯一的列 0 `}` 是 `} // namespace ngx_param_map`（带尾注释，trim 后不等于 "}"），而结构体本身以
//   `};` 收尾 ⇒ block_span 认不出候选、会一直找到文件末尾。所以这里必须扫 `trim_copy == "};"`。
// 找不到一律返回 false 并写清原因：变异/子用例不许静默跳过（fail-closed）。
bool find_create_key_struct_body(const std::vector<std::string> &lines, size_t &begin, size_t &end,
                                 std::string &err)
{
    const std::regex re_struct("^struct CreateFeatureInputKey");
    size_t st = 0;
    bool found = false;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        if (line_matches(trim_copy(lines[i]), re_struct))
        {
            st = i;
            found = true;
            break;
        }
    }
    if (!found)
    {
        err = "NgxParamMap.h 里找不到 struct CreateFeatureInputKey 的定义行";
        return false;
    }
    for (size_t j = st + 1; j < lines.size(); ++j)
    {
        if (trim_copy(lines[j]) == "};")
        {
            begin = st;
            end = j;
            return true;
        }
    }
    err = "struct CreateFeatureInputKey 没有找到结束的 };";
    return false;
}

// 定位 shader_failure 那处 release_all 发射点（`if (!ngxshaders::ensure_shaders(` 之后 kEmitWindow 行内的
//   exchange 守卫行）。N14 与 --selfcheck 第 7 节共用。
// ★ **不能**拿 `g_release_all.exchange(true` 本身当锚点：两处 exchange 行除缩进外**逐字节相同**，
//   锚点必然不唯一 ⇒ 变异根本施加不上，而 find_unique_line 会报「命中 2 行」而不是静默通过
//   （fail-closed），但这个变异就白写了。所以锚点取**唯一的判据行** `if (!ngxshaders::ensure_shaders(`。
bool find_shader_emit_line(const std::vector<std::string> &lines, size_t &idx, std::string &err)
{
    size_t anchor = 0;
    if (!find_unique_line(lines, "if (!ngxshaders::ensure_shaders(", nullptr, anchor, err))
        return false;
    for (size_t j = anchor + 1; j < lines.size() && j <= anchor + kEmitWindow; ++j)
    {
        if (has(lines[j], "g_release_all.exchange("))
        {
            idx = j;
            return true;
        }
    }
    err = "if (!ngxshaders::ensure_shaders( 之后 " + std::to_string(kEmitWindow) +
          " 行内没有 g_release_all.exchange(（发射点形态已变）";
    return false;
}

bool apply_mutation(int n, Sources &src, std::string &err)
{
    switch (n)
    {
    case 1:
    {
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr);",
                              "ngxguard::set_typed<ngxguard::kParamWidth>(p, display_w", idx, err))
            return false;
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        return true;
    }
    case 2:
    {
        // N2（2026-12-20）：create_feature 里紧跟 set_tex<kParamColor> 的观测宏整行删掉 ⇒ T-2 + T-15。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND],
                              "NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Color, gr);",
                              "set_tex<ngxguard::kParamColor>(g_params,", idx, err))
            return false;
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        return true;
    }
    case 3:
        return replace_in_line(src.raw[F_BACKEND], "ngxguard::kGuardWrapperCount", nullptr,
                               "ngxguard::kGuardWrapperCount", "10", err);
    case 4:
        src.raw[F_BACKEND].push_back(
            "static bool ngx_shape_guard_mutation_n4(unsigned raw) { if (raw == 4) return false; return true; }");
        return true;
    case 5:
        return replace_in_line(src.raw[F_BACKEND], "ngx_param_map::same_feature_input_key(now_key", nullptr,
                               "ngx_param_map::", "", err);
    case 6:
        src.raw[F_PARAMMAP_CPP].push_back(
            "bool same_feature_input_key(const CreateFeatureInputKey &a, const CreateFeatureInputKey &b) { return true; }");
        return true;
    case 7:
    {
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_PARAMMAP_H], "bool          is_hdr         = false;", nullptr, idx, err))
            return false;
        src.raw[F_PARAMMAP_H].insert(src.raw[F_PARAMMAP_H].begin() + static_cast<long>(idx) + 1,
                                     "    bool          zc            = false;");
        return true;
    }
    case 8:
        return replace_in_line(src.raw[F_BACKEND],
                               "pq != resolve_create_quality(inst.rw, inst.rh, inst.uw, inst.uh, false)", nullptr,
                               "inst.rw, inst.rh, inst.uw, inst.uh", "inst.rw, inst.rh, inst.uh, inst.uw", err);
    case 9:
    {
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND],
                              "ngx_provider_pick::Mode g_provider_mode = ngx_provider_pick::Mode::Auto;",
                              nullptr, idx, err))
            return false;
        src.raw[F_BACKEND].insert(src.raw[F_BACKEND].begin() + static_cast<long>(idx),
                                  "enum NgxProviderMode : int { kDummy = 0 };");
        return true;
    }
    case 10:
        return replace_in_line(src.raw[F_PARAMMAP_TEST], "test_reset();", nullptr, "test_reset();",
                               "//test_reset();", err);
    case 11:
        return replace_in_line(src.raw[F_FEATUREGATE_TEST], "return g_failures == 0 ? 0 : 1;", nullptr,
                               "return g_failures == 0 ? 0 : 1;", "return 0;", err);
    case 12:
        return replace_in_line(src.raw[F_BACKEND],
                               "static int resolve_create_quality(std::uint32_t render_w, std::uint32_t render_h,",
                               nullptr, "std::uint32_t render_w, std::uint32_t render_h,",
                               "std::uint32_t render_h, std::uint32_t render_w,", err);
    case 13:
    {
        // ★ 用 std::uint64_t 而不是 bool：N7 的类型在白名单里，N13 必须是「白名单外」的类型，
        //   否则它证明不了「不封闭」这件事。比较链与扰动表都不动（这正是 T-6 要抓的形态）。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_PARAMMAP_H], "bool          is_hdr         = false;", nullptr, idx,
                              err))
            return false;
        src.raw[F_PARAMMAP_H].insert(src.raw[F_PARAMMAP_H].begin() + static_cast<long>(idx) + 1,
                                     "    std::uint64_t zc_probe      = 0;");
        return true;
    }
    case 14:
    {
        // ★ N14 存在的唯一理由：T-12 必须拦住「发射点从 exchange(true) 退化成 store(true)」。
        //   退化后 T-8 仍然绿（日志标记只禁减少），T-1…T-11 也全绿 ⇒ 只有 T-12 会红。
        // ★ 替换必须**真的命中**：锚点唯一 / 找到待替换文本 / 替换后行形态对，三道任不过就返回失败
        //   ⇒ --selfcheck 打「FAIL N14 施加变异失败」并计一次失败，绝不静默变绿。
        size_t idx = 0;
        if (!find_shader_emit_line(src.raw[F_BACKEND], idx, err))
            return false;
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        const char *from = "g_release_all.exchange(true";
        const char *to = "g_release_all.store(true";
        const size_t pos = raw[idx].find(from);
        if (pos == std::string::npos)
        {
            err = "shader_failure 发射点（第 " + std::to_string(idx + 1) +
                  " 行）里找不到待替换文本: " + std::string(from);
            return false;
        }
        raw[idx].replace(pos, std::strlen(from), to);
        if (!has(raw[idx], to) || has(raw[idx], from))
        {
            err = "替换后第 " + std::to_string(idx + 1) + " 行形态不符（期望含 " + std::string(to) +
                  " 且不含 " + std::string(from) + "）";
            return false;
        }
        return true;
    }
    case 15:
    {
        // N15：一次性闸门整行删掉 ⇒ 每帧重复 Reset 一遍池资源的 ComPtr（c 腿红；e 的八行体也断）。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "g_let_go_released = true;", nullptr, idx, err))
            return false;
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        return true;
    }
    case 16:
    {
        // N16：紧跟原调用行**多复制**一行 destroy_instance(); ⇒ a 数成 4、b 的块内计数变 2、c 的窗口计数变 2。
        //   ★ 锚点必须带 prev_needle：全文件 destroy_instance(); 有 3 行（两处在别的函数里）。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "destroy_instance();", "g_let_go_released = true;", idx, err))
            return false;
        const std::string copy = src.raw[F_BACKEND][idx];
        src.raw[F_BACKEND].insert(src.raw[F_BACKEND].begin() + static_cast<long>(idx) + 1, copy);
        return true;
    }
    case 17:
    {
        // N17：把块内 destroy_instance(); 挪到该块 return StepResult::Stop; 之后紧邻一行 ⇒ b 的块内计数归零。
        //   ★ 挪到**紧邻**是为了让 c 保持绿（c 只看闸门后 kEmitWindow 行；挪得更远 c 也会红）。
        //     本变异同时让 e 的八行体断在第 5 个非空行（第 5 项成了日志行），所以它证明的是
        //     「T-13 这一条有牙」，不是「b 这一腿单独有牙」：实测没有任何变异单独打红 b
        //     （N16 连带 a/b/c/e、N17 连带 b/e、N17 远挪连带 b/c/e）；只有 f 那一半有 N20 单独证明。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "destroy_instance();", "g_let_go_released = true;", idx, err))
            return false;
        const std::string moved = src.raw[F_BACKEND][idx];
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        size_t gate = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "g_let_go_released = true;", nullptr, gate, err))
            return false;
        size_t ret = 0;
        bool found_ret = false;
        for (size_t j = gate + 1; j < src.raw[F_BACKEND].size() && j <= gate + 16; ++j)
        {
            if (trim_copy(src.raw[F_BACKEND][j]) == "return StepResult::Stop;")
            {
                ret = j;
                found_ret = true;
                break;
            }
        }
        if (!found_ret)
        {
            err = "g_let_go_released = true; 之后 16 行内没有 return StepResult::Stop;（放手块形态已变）";
            return false;
        }
        src.raw[F_BACKEND].insert(src.raw[F_BACKEND].begin() + static_cast<long>(ret) + 1, moved);
        return true;
    }
    case 18:
    {
        // N18：删掉守卫行 if (!g_let_go_released) ⇒ e 数成 0。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "if (!g_let_go_released)", nullptr, idx, err))
            return false;
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        return true;
    }
    case 19:
    {
        // N19：删掉内层 { 一行、保留 } ⇒ 只有闸门赋值受 if 保护，调用变成每帧执行（e 从第 1 个非空行就断）。
        //   ★ { 全文件数百处，必须带 prev_needle 才唯一。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "{", "if (!g_let_go_released)", idx, err))
            return false;
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        return true;
    }
    case 20:
    {
        // N20（2026-12-06 M-3）：把 DispatchContext::dev 从 ComPtr<ID3D11Device> 退回裸指针 ⇒
        //   同时打红 T-13 f 腿与 T-19 f 腿。用 find_dispatch_context_span 限定作用域（不全局搜文本，防注释撞词）。
        Span dc_span;
        if (!find_dispatch_context_span(src.stripped[F_BACKEND], dc_span, err))
            return false;
        size_t hit = 0;
        size_t hits = 0;
        for (size_t j = dc_span.begin; j <= dc_span.end; ++j)
        {
            if (trim_copy(src.stripped[F_BACKEND][j]) == "ComPtr<ID3D11Device> dev;")
            {
                hit = j;
                ++hits;
            }
        }
        if (hits != 1)
        {
            err = "N20 锚点在 struct DispatchContext 内命中 " + std::to_string(hits) + " 行（要求恰好 1 行）";
            return false;
        }
        const std::string &line = src.raw[F_BACKEND][hit];
        const size_t pos = line.find("ComPtr<ID3D11Device> dev;");
        if (pos == std::string::npos)
        {
            err = "N20 在原文对应行找不到 ComPtr<ID3D11Device> dev;";
            return false;
        }
        src.raw[F_BACKEND][hit] =
            line.substr(0, pos) + "ID3D11Device *dev = nullptr;" + line.substr(pos + std::strlen("ComPtr<ID3D11Device> dev;"));
        return true;
    }
    case 21:
    {
        // N21：后端插入一处 quality_from_ratio 调用（行内替换，不增删行）⇒ 只打红 T-14 的 c 腿。
        //   ★ 锚点必须带 "const " 前缀：该行是唯一以 const ... QualityDecision d = 开头的行。
        return replace_in_line(src.raw[F_BACKEND], "const ngx_param_map::QualityDecision d =", nullptr,
                               "const ngx_param_map::QualityDecision d =",
                               "const int legacy_ratio = quality_from_ratio(render_w, display_w); "
                               "const ngx_param_map::QualityDecision d =",
                               err);
    }
    case 22:
    {
        // N22：把 .h 里的声明整行换成 inline 定义（行内替换，不增删行）⇒ T-14 的 a 腿（.h 定义 1 处）
        //   与 b 腿（.h 声明 0 处）同时断。★ 锚点必须是完整声明行，单看函数名会同时命中注释。
        return replace_in_line(src.raw[F_PARAMMAP_H], "int perf_quality_for_create(int quality);", nullptr,
                               "int perf_quality_for_create(int quality);",
                               "static int perf_quality_for_create(int quality) { return quality; }", err);
    }
    case 23:
    {
        // N23（2026-12-20）：NgxParamGuard.h 批量写入里 Color 的 set_raw_checked 表项换成 Depth、
        //   cur_key 行不动 ⇒ T-15 批量语义通道必须红（Color 在 create_feature 仍出现，集合相等抓不到）。
        return replace_in_line(src.raw[F_GUARD_H], "set_raw_checked<kParamColor>(param, batch->color);", nullptr,
                               "kParamColor", "kParamDepth", err);
    }
    case 24:
    {
        // N24（2026-12-03）：第 4 个 scope 文件里注释掉一个用例调用 ⇒ 定义 6 / 调用 5，只打红 T-10。
        //   ① 用**行内加 // 前缀**而不是删整行：保持源文件结构与调用行数稳定，避免触及不相干的结构差异，
        //      确保 T-10 的调用数差不被别的变化盖住（负例要证明的是「抓到了漏调用」）。
        //   ② 锚点 test_shape(); 在**未剥注释的原文**里唯一（replace_in_line 作用在 src.raw 上）：
        //      :232 是唯一带分号的调用行；:125 的定义不带分号、:172 的注释不含该串 ⇒ 都不构成第二命中。
        //      replace_in_line 自带唯一性 fail-closed（命中 != 1 行即返回失败），不靠人工盯着锚点。
        //   ③ 变红集合恰好 T-10：T-11 只看失败返回语句（未动），其余判据扫的是别的文件。
        return replace_in_line(src.raw[F_DEPTHSRVFMT_TEST], "test_shape();", nullptr, "test_shape();",
                               "//test_shape();", err);
    }
    case 25:
    {
        // N25（T-16 腿 b/c 的负例，2026-12-03）：在 create_feature 函数体内插入一对「Set + 观测」，
        //   让写入点总数 13 → 14、且新 token（macro:Reset）未登记 ⇒ 只打红 T-16。
        //   ★ 2026-12-05：插入的那处 Set 用**裸 set_i32** 形态而不是 set_typed<kParamReset> ——
        //     T-15 新加了「Set 侧 set_typed 调用点」计数闸门（当年为 30，2026-12-20 批量化后为 18），
        //     插入一处 set_typed 会让它
        //     连带变红，破坏本变异「只红 T-16」的单变量前提；裸形态只增加未登记写入点，不进该计数。
        //   ★ 锚点必须在**函数体内**且全文件唯一：kParamCreateFlags 的写点实测只有这一行。
        //     教训（计划 R1 B1）：拿 dispatch 里的行当锚点会把变异施到函数外，T-16 根本不红。
        //   ★ 成对插入：只插 Set 会先打红 T-1/T-2 的配对判据 —— 那不是本变异要证明的东西（§一.4 单变量）。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND],
                              "ngxguard::set_typed<ngxguard::kParamCreateFlags>(g_params, flags, &gr);",
                              nullptr, idx, err))
            return false;
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        raw.insert(raw.begin() + static_cast<long>(idx),
                   "    ngxguard::set_i32(g_params, NVSDK_NGX_Parameter_Reset, 0, &gr);");
        raw.insert(raw.begin() + static_cast<long>(idx) + 1,
                   "    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Reset, gr);");
        return true;
    }
    case 26:
    {
        // N26（T-16 腿 e/f 的负例，2026-12-03）：把 key 字段 create_flags 在**各出现处一致地**改名
        //   create_flags_x —— T-6 的字段集仍然相等（绿），但映射表指向的字段不存在、新字段也没有来源
        //   ⇒ 只打红 T-16。这正是 T-6 抓不到、T-16 必须抓的形态。
        //   ★ 必须整段改完：只改扰动表会让 F3 同时含新旧名 ⇒ T-6 也红，掩盖「T-16 单独有牙」（§一.4）。
        //   ★ 选 create_flags 而不是 perf_quality（2026-12-05 订正）：T-6 的填值点来源锚把
        //     「k.perf_quality = resolve_create_quality(」整段钉住，任何对 perf_quality 的改名都会
        //     连带打红 T-6 ⇒ 本变异就不再是「只红 T-16」。改钉一个没有来源锚的字段，语义不变。
        //   ★ 「整词」用 \b 边界：build_create_flags / create_flags_x 这类名字不会被误改。
        const std::regex re_word("\\bcreate_flags\\b");
        size_t renamed = 0;
        auto rename_span = [&](std::vector<std::string> &lines, size_t begin, size_t end) {
            for (size_t i = begin; i <= end; ++i)
            {
                const std::string replaced = std::regex_replace(lines[i], re_word, "create_flags_x");
                if (replaced != lines[i])
                {
                    lines[i] = replaced;
                    ++renamed;
                }
            }
        };

        size_t sb = 0;
        size_t se = 0;
        if (!find_create_key_struct_body(src.raw[F_PARAMMAP_H], sb, se, err))
            return false;
        rename_span(src.raw[F_PARAMMAP_H], sb + 1, se - 1);

        size_t fn = 0;
        if (!find_unique_line(src.raw[F_PARAMMAP_CPP],
                              "bool same_feature_input_key(const CreateFeatureInputKey &a", nullptr, fn,
                              err))
            return false;
        {
            Span span;
            if (!block_span(src.raw[F_PARAMMAP_CPP], fn, span))
            {
                err = "same_feature_input_key 的函数体没有找到结束的右花括号";
                return false;
            }
            rename_span(src.raw[F_PARAMMAP_CPP], span.begin, span.end);
        }

        size_t tf = 0;
        if (!find_unique_line(src.raw[F_PARAMMAP_TEST], "void test_same_feature_input_key()", nullptr,
                              tf, err))
            return false;
        {
            Span span;
            if (!block_span(src.raw[F_PARAMMAP_TEST], tf, span))
            {
                err = "test_same_feature_input_key 的函数体没有找到结束的右花括号";
                return false;
            }
            rename_span(src.raw[F_PARAMMAP_TEST], span.begin, span.end);
        }
        // 2026-12-05：T-6 的字段集从三个扩到六个（多了填值点与两条 key 日志实参），因此「一致改名」
        //   也必须把这六处全改到（三处旧字段集 + 新增的填值点与两条 key 日志实参）—— 否则 T-6 会因
        //   「填值点 / 日志还是旧名」变红，N26 就退化成与 N7/N13 同型的负例，
        //   丢掉「T-6 绿、只有 T-16 红」这条证明。
        size_t kf = 0;
        if (!find_unique_line(src.raw[F_BACKEND],
                              "static CreateFeatureInputKey make_feature_input_key_from(", nullptr, kf,
                              err))
            return false;
        {
            Span span;
            if (!block_span(src.raw[F_BACKEND], kf, span))
            {
                err = "make_feature_input_key_from 的函数体没有找到结束的右花括号";
                return false;
            }
            rename_span(src.raw[F_BACKEND], span.begin, span.end);
        }
        size_t rf = 0;
        if (!find_unique_line(src.raw[F_BACKEND],
                              "static void record_feature_create_failure(", nullptr, rf, err))
            return false;
        {
            Span span;
            if (!block_span(src.raw[F_BACKEND], rf, span))
            {
                err = "record_feature_create_failure 的函数体没有找到结束的右花括号";
                return false;
            }
            rename_span(src.raw[F_BACKEND], span.begin, span.end);
        }
        // key_retry 那条日志的实参是 dispatch 体内的局部量 now_key，按内容定位（行号会随主链重排漂移）。
        if (!replace_in_line(src.raw[F_BACKEND], "now_key.create_flags", nullptr, "now_key.create_flags",
                             "now_key.create_flags_x", err))
            return false;
        if (renamed == 0)
        {
            err = "N26 在各作用域内一个整词 create_flags 都没改到（锚点漂移）";
            return false;
        }
        return true;
    }
    case 27:
    {
        // N27（T-16 腿 d′ 的负例，2026-12-03）：在 create_feature 函数体内把 Width 那一对
        //   Set + 观测整体改成 Height。总数仍 13、两个 token 都合法 ⇒ 腿 b/c 绿；已登记的
        //   typed:kParamWidth 在函数体里不再出现 ⇒ 只腿 d′ 红。
        //   ★ 必须**限定在函数体内**：dispatch 里另有一行逐字节相同的 set_typed<kParamWidth>
        //     （实测全文件 2 处），观测宏那一行全文件 4 处 ⇒ 不限作用域时 replace_in_line 的
        //     唯一性保护会拒绝（报「命中 N 行」而不是静默通过，fail-closed）。
        size_t def = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "static bool create_feature(", nullptr, def, err))
            return false;
        Span span;
        if (!block_span(src.raw[F_BACKEND], def, span))
        {
            err = "create_feature 的函数体没有找到结束的右花括号";
            return false;
        }
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t set_line = 0;
        size_t set_hits = 0;
        for (size_t i = span.begin; i <= span.end; ++i)
        {
            if (has(raw[i], "ngxguard::set_typed<ngxguard::kParamWidth>(g_params, inst.rw, &gr);"))
            {
                set_line = i;
                ++set_hits;
            }
        }
        if (set_hits != 1)
        {
            err = "create_feature 函数体内含 kParamWidth 写点的行有 " + std::to_string(set_hits) +
                  " 行（要求恰好 1 行）";
            return false;
        }
        size_t log_line = set_line + 1;
        while (log_line <= span.end && is_blank(raw[log_line]))
            ++log_line;
        if (log_line > span.end ||
            !has(raw[log_line], "NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr);"))
        {
            err = "kParamWidth 写点的下一非空行不是对应的观测宏（形态已变）";
            return false;
        }
        const size_t p1 = raw[set_line].find("kParamWidth");
        raw[set_line].replace(p1, std::strlen("kParamWidth"), "kParamHeight");
        const size_t p2 = raw[log_line].find("NVSDK_NGX_Parameter_Width");
        raw[log_line].replace(p2, std::strlen("NVSDK_NGX_Parameter_Width"),
                              "NVSDK_NGX_Parameter_Height");
        return true;
    }
    case 28:
    {
        // N28（T-17 a 腿的负例，2026-12-04）：把 ensure_init_publish 的签名改名 ⇒ 6 个顶层函数
        //   只剩 5 个。等价于「把这一段合并回上一段」的可观测后果，但不破坏花括号结构
        //   （真合并会让 T-17 的 block_span 先定位失败，红的原因就说不清是「少一个函数」还是「括号坏了」）。
        //   ★ 函数体一个字都不动：日志行只「跟着改名」，T-8 的标记计数不变 ⇒ 只打红 T-17。
        return replace_in_line(src.raw[F_BACKEND], "static void ensure_init_publish(InitContext &ctx)", nullptr,
                               "static void ensure_init_publish(InitContext &ctx)",
                               "static void ensure_init_publish2(InitContext &ctx)", err);
    }
    case 29:
    {
        // N29（T-17 b 腿的负例，2026-12-04）：在 wrapper 里插 70 行注释 ⇒ 27+70=97 > 80。
        //   ★ 必须插够行数：审核 R3 实测「插 30 行」时（当时的基线 21 行）51 ≤ 80，判据压根红不了，
        //     而自检照样「通过」（它证明的是别的判据，不是这条上限）。
        //   ★ 插在 InitContext ctx; 之后（函数体内部）：插在签名之前会把行数算到上一个函数头上。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "    InitContext ctx;", nullptr, idx, err))
            return false;
        std::vector<std::string> pad(70, "    // N29 padding");
        src.raw[F_BACKEND].insert(src.raw[F_BACKEND].begin() + static_cast<long>(idx) + 1, pad.begin(),
                                  pad.end());
        return true;
    }
    case 30:
    {
        // N30（T-17 c 腿的负例，2026-12-04）：把 F3 末尾那条 log_ngx_error **整段搬走**（搬进
        //   observe_raw_str 末尾）⇒ F3 内日志 0 处。日志行本身**不删除** ⇒ T-8 的标记计数不变，
        //   只有 T-17 会红（这正是「日志还在、但不再由这一段保证」的形态）。
        //   ★ 只搬 log_ngx_error 那一条调用；结构不变式的注释块留在原地（注释不参与 c 腿计数）。
        size_t f3 = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "static void ensure_init_observe_feature_req(InitContext &ctx)",
                              nullptr, f3, err))
            return false;
        Span span;
        if (!block_span(src.raw[F_BACKEND], f3, span))
        {
            err = "F3 的函数体没有找到结束的右花括号";
            return false;
        }
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t log_at = 0;
        size_t log_hits = 0;
        for (size_t i = span.begin; i <= span.end; ++i)
        {
            if (has(raw[i], "log_ngx_error(L\"ngx_core feature_req at=preinit "))
            {
                log_at = i;
                ++log_hits;
            }
        }
        if (log_hits != 1)
        {
            err = "F3 内 feature_req 日志调用点命中 " + std::to_string(log_hits) + " 行（要求恰好 1 行）";
            return false;
        }
        size_t log_end = log_at;
        while (log_end <= span.end && !has(raw[log_end], ");"))
            ++log_end;
        if (log_end > span.end)
        {
            err = "feature_req 日志调用的右括号行没找到（形态已变）";
            return false;
        }
        const std::vector<std::string> moved(raw.begin() + static_cast<long>(log_at),
                                             raw.begin() + static_cast<long>(log_end) + 1);
        raw.erase(raw.begin() + static_cast<long>(log_at), raw.begin() + static_cast<long>(log_end) + 1);
        // 重新定位 observe_raw_str（删行后下标已变）。
        size_t helper = 0;
        if (!find_unique_line(raw, "static void observe_raw_str(FeatureReqObservation &obs)", nullptr, helper, err))
            return false;
        Span hs;
        if (!block_span(raw, helper, hs))
        {
            err = "observe_raw_str 的函数体没有找到结束的右花括号";
            return false;
        }
        raw.insert(raw.begin() + static_cast<long>(hs.end), moved.begin(), moved.end());
        return true;
    }
    case 31:
    {
        // N31（T-17 d 腿的负例，2026-12-04）：把顶层无条件的 observe_proxy 调用包进 if ⇒ 缩进
        //   4 → 8。原文 2573–2581 是 2559 关闭 if/else **之后**的顶层语句；包进 if 就变成
        //   「只有 ok==1 才归因」—— 这正是 SDS §2.3 红线要求禁止的那种「用 obs 当跳过依据」。
        //   ★ 只加两行 if/}：调用行文本不变（trim 后仍等于 "observe_proxy(obs, ctx.hit);"），
        //     唯一变的是缩进 ⇒ 红的原因唯一。
        size_t f3 = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "static void ensure_init_observe_feature_req(InitContext &ctx)",
                              nullptr, f3, err))
            return false;
        Span span;
        if (!block_span(src.raw[F_BACKEND], f3, span))
        {
            err = "F3 的函数体没有找到结束的右花括号";
            return false;
        }
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t call_at = 0;
        size_t call_hits = 0;
        for (size_t i = span.begin; i <= span.end; ++i)
        {
            // 用子串匹配（raw 行尾带注释）；唯一性由 call_hits 断言兜底。
            if (has(raw[i], "observe_proxy(obs, ctx.hit);"))
            {
                call_at = i;
                ++call_hits;
            }
        }
        if (call_hits != 1)
        {
            err = "F3 内 observe_proxy(obs, ctx.hit); 命中 " + std::to_string(call_hits) + " 行（要求恰好 1 行）";
            return false;
        }
        raw[call_at] = "        observe_proxy(obs, ctx.hit);";
        raw.insert(raw.begin() + static_cast<long>(call_at), "    if (ctx.obs.ok == 1)");
        raw.insert(raw.begin() + static_cast<long>(call_at) + 1, "    {");
        raw.insert(raw.begin() + static_cast<long>(call_at) + 3, "    }");
        return true;
    }
    case 32:
    {
        // N32（T-17 d 腿的负例，2026-12-04，审核者报的「无花括号 if」假通过形态）：把顶层无条件的
        //   observe_proxy 调用变成**无花括号 if** 的语句体 —— 只在它前面插一行
        //   `    if (ctx.obs.ok == 1)`，**调用行本身一个字都不改**（仍是 4 空格）。
        //   ★ 为什么必须有这条：N31 是**带花括号**的形态，缩进 4 → 8 ⇒ 旧 d 腿能抓到；
        //     无花括号形态缩进不变、只多一行 ⇒ 旧 d 腿**完全看不见**（审核者已复现：把
        //     NgxBackend.cpp:2731 的空行换成那一行 if，18 checks 仍然全绿）。
        size_t f3 = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "static void ensure_init_observe_feature_req(InitContext &ctx)",
                              nullptr, f3, err))
            return false;
        Span span;
        if (!block_span(src.raw[F_BACKEND], f3, span))
        {
            err = "F3 的函数体没有找到结束的右花括号";
            return false;
        }
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t call_at = 0;
        size_t call_hits = 0;
        for (size_t i = span.begin; i <= span.end; ++i)
        {
            if (has(raw[i], "observe_proxy(obs, ctx.hit);"))
            {
                call_at = i;
                ++call_hits;
            }
        }
        if (call_hits != 1)
        {
            err = "F3 内 observe_proxy(obs, ctx.hit); 命中 " + std::to_string(call_hits) + " 行（要求恰好 1 行）";
            return false;
        }
        raw.insert(raw.begin() + static_cast<long>(call_at), "    if (ctx.obs.ok == 1)");
        return true;
    }
    case 33:
    {
        // N33（T-17 d 腿的负例，2026-12-04 R2 复核）：把顶层 observe_proxy 变成**无花括号 do** 的循环体 ——
        //   只在它前面插一行 `    do`，调用行本身一字不改（仍是 4 空格）。
        //   ★ 为什么：`do` 与 if/while/for 属同一类「不需要花括号就能引一条语句」的关键字，
        //     旧 kKw 只有 {if, else, while, for} ⇒ 复核者实测 `p_do` 变体不红。
        // 定位 F3 里唯一的 observe_proxy 调用行（与 N32 同一套断言，命中不唯一即报错）。
        size_t f3 = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "static void ensure_init_observe_feature_req(InitContext &ctx)",
                              nullptr, f3, err))
            return false;
        Span span;
        if (!block_span(src.raw[F_BACKEND], f3, span))
        {
            err = "F3 的函数体没有找到结束的右花括号";
            return false;
        }
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t call_at = 0;
        size_t call_hits = 0;
        for (size_t i = span.begin; i <= span.end; ++i)
        {
            if (has(raw[i], "observe_proxy(obs, ctx.hit);"))
            {
                call_at = i;
                ++call_hits;
            }
        }
        if (call_hits != 1)
        {
            err = "F3 内 observe_proxy(obs, ctx.hit); 命中 " + std::to_string(call_hits) + " 行（要求恰好 1 行）";
            return false;
        }
        raw.insert(raw.begin() + static_cast<long>(call_at), "    do");
        return true;
    }
    case 34:
    {
        // N34（T-17 d 腿的负例，2026-12-04 R2 复核）：把顶层 observe_proxy 变成**无花括号 switch** 的语句体 ——
        //   只插一行 `    switch (ctx.obs.ok)`（switch 头与调用**不同行**），调用行一字不改。
        //   ★ 为什么：`switch (x) stmt;` 合法但极罕见，旧 kKw 漏了它 ⇒ 复核者实测 `p_switch` 变体不红。
        // 同上：定位 F3 里唯一的 observe_proxy 调用行。
        size_t f3 = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "static void ensure_init_observe_feature_req(InitContext &ctx)",
                              nullptr, f3, err))
            return false;
        Span span;
        if (!block_span(src.raw[F_BACKEND], f3, span))
        {
            err = "F3 的函数体没有找到结束的右花括号";
            return false;
        }
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t call_at = 0;
        size_t call_hits = 0;
        for (size_t i = span.begin; i <= span.end; ++i)
        {
            if (has(raw[i], "observe_proxy(obs, ctx.hit);"))
            {
                call_at = i;
                ++call_hits;
            }
        }
        if (call_hits != 1)
        {
            err = "F3 内 observe_proxy(obs, ctx.hit); 命中 " + std::to_string(call_hits) + " 行（要求恰好 1 行）";
            return false;
        }
        raw.insert(raw.begin() + static_cast<long>(call_at), "    switch (ctx.obs.ok)");
        return true;
    }
    case 35:
    {
        // N35（T-19 a/c/e 腿的负例，2026-12-04）：表里删掉 dispatch_step_shaders 一项 ⇒
        //   表项 11、顺序错位、缺名，同时全文件 dispatch_step_ 出现次数 24 → 23。
        Span tbl;
        std::string terr;
        if (!table_span(src.stripped[F_BACKEND], tbl, terr))
        {
            err = "N35 " + terr;
            return false;
        }
        return replace_in_line(src.raw[F_BACKEND],
                               "dispatch_step_zerocopy, dispatch_step_feature, dispatch_step_shaders,", nullptr,
                               " dispatch_step_shaders,", "", err);
    }
    case 36:
    {
        // N36（T-19 c 腿的负例，2026-12-04）：交换表里 feature / shaders 两项 ⇒ 第 11 / 12 项顺序错位。
        Span tbl;
        std::string terr;
        if (!table_span(src.stripped[F_BACKEND], tbl, terr))
        {
            err = "N36 " + terr;
            return false;
        }
        return replace_in_line(src.raw[F_BACKEND],
                               "dispatch_step_zerocopy, dispatch_step_feature, dispatch_step_shaders,", nullptr,
                               "dispatch_step_feature, dispatch_step_shaders,",
                               "dispatch_step_shaders, dispatch_step_feature,", err);
    }
    case 37:
    {
        // N37（T-19 d 腿的负例，2026-12-04）：dispatch_step_shaders 里唯一的 Stop 改成 Proceed。
        //   ★ 锚点按**行前缀**命中（现在这行没有行尾注释；按前缀写可避免以后加注释时静默失效）。
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        Span sp;
        if (!step_span(raw, src.stripped[F_BACKEND], "shaders", sp, err))
            return false;
        const std::regex re_stop("^\\s*return StepResult::Stop;");
        size_t hit = 0;
        size_t hits = 0;
        for (size_t j = sp.begin; j <= sp.end; ++j)
        {
            if (std::regex_search(src.stripped[F_BACKEND][j], re_stop))
            {
                hit = j;
                ++hits;
            }
        }
        if (hits != 1)
        {
            err = "N37 锚点命中 " + std::to_string(hits) + " 行（要求恰好 1 行）";
            return false;
        }
        const size_t pos = raw[hit].find("StepResult::Stop");
        if (pos == std::string::npos)
        {
            err = "N37 锚点行里找不到 StepResult::Stop";
            return false;
        }
        raw[hit].replace(pos, std::strlen("StepResult::Stop"), "StepResult::Proceed");
        return true;
    }
    case 38:
    {
        // N38（T-19 b 腿的负例，2026-12-04）：驱动里插一句业务语句 ⇒ 白名单必红。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND], "    DispatchContext c { in, ctx, instance_key };", nullptr,
                              idx, err))
            return false;
        src.raw[F_BACKEND].insert(src.raw[F_BACKEND].begin() + static_cast<long>(idx) + 1,
                                  "    if (c.frame_count == 0) return false;");
        return true;
    }
    case 39:
    {
        // N39（T-19 f 腿的负例，2026-12-06 M-3）：把 dispatch_step_prologue 的 ReleaseAndGetAddressOf
        //   改成裸 GetDevice(&raw_dev) + c.dev = raw_dev;（COM 二次 AddRef 每帧泄漏）。
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        Span sp;
        if (!step_span(raw, src.stripped[F_BACKEND], "prologue", sp, err))
            return false;
        size_t hit = 0;
        size_t hits = 0;
        for (size_t j = sp.begin; j <= sp.end; ++j)
        {
            if (trim_copy(src.stripped[F_BACKEND][j]) == "ctx->GetDevice(c.dev.ReleaseAndGetAddressOf());")
            {
                hit = j;
                ++hits;
            }
        }
        if (hits != 1)
        {
            err = "N39 锚点在 dispatch_step_prologue 内命中 " + std::to_string(hits) + " 行（要求恰好 1 行）";
            return false;
        }
        raw[hit] = "    ID3D11Device *raw_dev = nullptr; ctx->GetDevice(&raw_dev); c.dev = raw_dev;";
        return true;
    }
    case 40:
    {
        // N40（T-19 h 腿的负例，2026-12-04）：把 dispatch_step_zerocopy 内最后一个 #endif 挪到函数外。
        //   ★ 删行后必须**重新定位** span（} 的下标已 -1），且插在 span.end + 1（} 之后）：
        //     插在 span.end（} 之前）时 #endif 仍在函数区间内 ⇒ 腿 h 看不出差异（SDS §8.3 #2 / R15）。
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        Span sp;
        if (!step_span(raw, src.stripped[F_BACKEND], "zerocopy", sp, err))
            return false;
        size_t endif_line = 0;
        bool found = false;
        for (size_t j = sp.begin; j <= sp.end; ++j)
        {
            if (raw[j].rfind("#endif", 0) == 0)
            {
                endif_line = j;
                found = true;
            }
        }
        if (!found)
        {
            err = "N40 在 dispatch_step_zerocopy 内找不到 #endif";
            return false;
        }
        raw.erase(raw.begin() + static_cast<long>(endif_line));
        // 删行后 raw 与 stripped 已错位；签名行与花括号都无注释 ⇒ 直接用 raw 充当两份输入。
        Span sp2;
        if (!step_span(raw, raw, "zerocopy", sp2, err))
            return false;
        if (sp2.end + 1 > raw.size())
        {
            err = "N40 插入位置越界（span.end + 1 > 行数）";
            return false;
        }
        raw.insert(raw.begin() + static_cast<long>(sp2.end) + 1, "#endif");
        return true;
    }
    case 41:
    {
        // N41（T-19 i 腿的负例，2026-12-06 M-3）：删掉 dispatch_step_instance 里的 c.dev.Reset();。
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        Span sp;
        if (!step_span(raw, src.stripped[F_BACKEND], "instance", sp, err))
            return false;
        size_t hit = 0;
        size_t hits = 0;
        for (size_t j = sp.begin; j <= sp.end; ++j)
        {
            if (trim_copy(src.stripped[F_BACKEND][j]) == "c.dev.Reset();")
            {
                hit = j;
                ++hits;
            }
        }
        if (hits != 1)
        {
            err = "N41 锚点在 dispatch_step_instance 内命中 " + std::to_string(hits) + " 行（要求恰好 1 行）";
            return false;
        }
        raw.erase(raw.begin() + static_cast<long>(hit));
        return true;
    }
    case 42:
    {
        // N42（T-6 的 F4 腿负例，2026-12-05）：填值点把 k.is_hdr 改名成结构体里没有的 k.is_hdrr。
        //   ★ 用「改名」而不是「删行」：改名保持行数与结构锚点完全不变，且正是「加了字段忘填」的
        //     等价形态（F4 少一个成员、多一个表外名字）。
        //   锚点 k.is_hdr 在 NgxBackend.cpp 未剥注释的原文里恰好 1 行（实测），且 replace_in_line
        //   自带唯一性 fail-closed（命中 != 1 行即失败），不靠人工盯着锚点。
        return replace_in_line(src.raw[F_BACKEND], "k.is_hdr", nullptr, "k.is_hdr", "k.is_hdrr", err);
    }
    case 43:
    {
        // N43（T-16 腿 i 的负例，2026-12-05）：diag_check_create_params 里第一对回读
        //   get_typed<kParamWidth> + 紧跟的观测宏**成对**改成 kParamReset / NVSDK_NGX_Parameter_Reset。
        //   效果：回读集合从 {Width,Height,OutWidth,OutHeight,PerfQualityValue} 变成
        //   {Reset,Height,OutWidth,OutHeight,PerfQualityValue} ⇒ typed:kParamWidth 既没回读也不在
        //   豁免表 ⇒ 腿 i 红（只红 T-16）。
        //   ★ 必须成对改：只改模板实参时观测行仍是 ..._Width ⇒ T-15 的 g3 语义通道（表项宏 vs
        //     日志宏）跟着红，掩码变成 (1<<15)|(1<<16)、N43 MISMATCH。成对改后 g3 两侧仍一致。
        //   ★ 锚点不能用观测行：NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr); 全文件 4 处；
        //     用 get_typed<ngxguard::kParamWidth> 那一行（全文件 1 处）定位，再改它的下一行。
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t idx = 0;
        if (!find_unique_line(raw, "get_typed<ngxguard::kParamWidth>", nullptr, idx, err))
            return false;
        if (idx + 1 >= raw.size() ||
            !has(raw[idx + 1], "NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width,"))
        {
            err = "N43 回读调用行的下一行不是 NVSDK_NGX_Parameter_Width 的观测行（回读序列已变）";
            return false;
        }
        const size_t get_pos = raw[idx].find("kParamWidth>");
        if (get_pos == std::string::npos)
        {
            err = "N43 回读调用行里找不到 kParamWidth>";
            return false;
        }
        raw[idx].replace(get_pos, std::strlen("kParamWidth>"), "kParamReset>");
        const size_t log_pos = raw[idx + 1].find("NVSDK_NGX_Parameter_Width");
        if (log_pos == std::string::npos)
        {
            err = "N43 观测行里找不到 NVSDK_NGX_Parameter_Width";
            return false;
        }
        raw[idx + 1].replace(log_pos, std::strlen("NVSDK_NGX_Parameter_Width"),
                              "NVSDK_NGX_Parameter_Reset");
        return true;
    }
    case 44:
    {
        // N44（T-16 腿 i 的「豁免 ∩ 回读」负例，2026-12-05）：diag_check_create_params 里
        //   PerfQualityValue 那一对回读**成对**改成 kParamSubrectWidth / 它的表项宏。
        //   效果：回读集合从 {Width,Height,OutWidth,OutHeight,PerfQualityValue} 变成
        //   {SubrectWidth,Height,OutWidth,OutHeight} ⇒ 两条报文都落在 T-16 内：
        //     ① typed:kParamPerfQualityValue 既没回读也不在豁免表 ⇒ 漏项；
        //     ② typed:kParamSubrectWidth 在豁免表里、现在又被回读 ⇒ 豁免 ∩ 回读。
        //   ★ 为什么挑 SubrectWidth：它在 kReadBackExempt 里（N43 用的 kParamReset 不在表里，
        //     只能触发①），且它本身是 create_feature 的已登记写入点 ⇒ 正对照② 仍绿。
        //   ★ 必须成对改：只改模板实参时观测行仍是 ..._PerfQualityValue ⇒ T-15 的 g3 语义通道
        //     跟着红，掩码变成 (1<<15)|(1<<16)。成对改后 g3 两侧仍一致（实测只红 T-16）。
        //   ★ 锚点用 get_typed<...> 调用行（全文件 1 处），再改它的下一行。
        std::vector<std::string> &raw = src.raw[F_BACKEND];
        size_t idx = 0;
        if (!find_unique_line(raw, "get_typed<ngxguard::kParamPerfQualityValue>", nullptr, idx, err))
            return false;
        if (idx + 1 >= raw.size() ||
            !has(raw[idx + 1], "NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_PerfQualityValue,"))
        {
            err = "N44 回读调用行的下一行不是 NVSDK_NGX_Parameter_PerfQualityValue 的观测行";
            return false;
        }
        const size_t get_pos = raw[idx].find("kParamPerfQualityValue>");
        if (get_pos == std::string::npos)
        {
            err = "N44 回读调用行里找不到 kParamPerfQualityValue>";
            return false;
        }
        raw[idx].replace(get_pos, std::strlen("kParamPerfQualityValue>"), "kParamSubrectWidth>");
        const size_t log_pos = raw[idx + 1].find("NVSDK_NGX_Parameter_PerfQualityValue");
        if (log_pos == std::string::npos)
        {
            err = "N44 观测行里找不到 NVSDK_NGX_Parameter_PerfQualityValue";
            return false;
        }
        raw[idx + 1].replace(log_pos, std::strlen("NVSDK_NGX_Parameter_PerfQualityValue"),
                              "NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width");
        return true;
    }
    case 45:
    {
        // N45（2026-12-20）：删掉 dispatch_step_params 里紧跟批量调用的观测宏整行
        //   ⇒ 批量调用未配对（T-1）+ 观测宏总数 -1（T-2）+ T-19 g 腿 NGX_VT_GUARD_LOG 1→0。
        size_t idx = 0;
        if (!find_unique_line(src.raw[F_BACKEND],
                              "NGX_VT_GUARD_LOG(failed_key != nullptr ? failed_key : \"dispatch_frame_batch\", gr);",
                              "ngxguard::set_frame_params_batch(g_params,", idx, err))
            return false;
        src.raw[F_BACKEND].erase(src.raw[F_BACKEND].begin() + static_cast<long>(idx));
        return true;
    }
    case 46:
    {
        // N46（2026-12-20）：NgxParamGuard.h 批量写入内 ExposureScale 的 set_raw_checked 整行退回裸
        //   param->Set（保留缩进与上一行 cur_key）⇒ T-15 批量计数/键名通道 17→16。
        return replace_in_line(src.raw[F_GUARD_H],
                               "set_raw_checked<kParamExposureScale>(param, batch->exposure_scale);", nullptr,
                               "set_raw_checked<kParamExposureScale>(param, batch->exposure_scale);",
                               "param->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, batch->exposure_scale);", err);
    }
    default:
        err = "未知变异编号";
        return false;
    }
}

int expected_red_mask(int n)
{
    switch (n)
    {
    case 1:
        return (1 << 1) | (1 << 2);
    case 2:
        return (1 << 2) | (1 << 15); // T-2 + T-15（T-15 tex 日志覆盖 4→3）
    case 3:
        return (1 << 3);
    case 4:
        return (1 << 4);
    case 5:
    case 6:
        return (1 << 5);
    case 7:
        return (1 << 6) | (1 << 16); // T-6 + T-16（新字段无来源 + 计数 11≠10）
    case 8:
    case 12:
        return (1 << 7);
    case 9:
        return (1 << 9);
    case 10:
        return (1 << 10);
    case 11:
        return (1 << 11);
    case 13:
        return (1 << 6) | (1 << 16); // T-6 + T-16（同 N7）
    case 14:
        return (1 << 12); // T-12 = kCheckNames[12]
    case 15:
    case 16:
    case 17:
    case 18:
    case 19:
        return (1 << 13); // T-13 = kCheckNames[13]
    case 20:
        return (1 << 13) | (1 << 18); // T-13 + T-19（DispatchContext::dev 退回裸指针）
    case 21:
    case 22:
        return (1 << 14); // T-14 = kCheckNames[14]
    case 23:
        return (1 << 15); // T-15 = kCheckNames[15]
    case 24:
        return (1 << 10); // T-10 = kCheckNames[10]
    case 25:
    case 26:
    case 27:
        return (1 << 16); // T-16 = kCheckNames[16]
    case 28:
    case 29:
    case 30:
    case 31:
    case 32:
    case 33:
    case 34:
        return (1 << 17); // T-17 = kCheckNames[17]
    case 35:
    case 36:
    case 37:
    case 38:
    case 39:
    case 40:
    case 41:
        return (1 << 18); // T-19 = kCheckNames[18]
    case 42:
        return (1 << 6); // T-6 = kCheckNames[6]
    case 43:
        return (1 << 16); // T-16 = kCheckNames[16]（腿 i：Width 失去回读；成对改名故 T-15 仍绿）
    case 44:
        return (1 << 16); // T-16 = kCheckNames[16]（腿 i：漏项 + 豁免∩回读各一条；成对改名故 T-15 仍绿）
    case 45:
        return (1 << 1) | (1 << 2) | (1 << 18); // T-1 + T-2 + T-19（批量调用未配对 / 观测宏 1→0）
    case 46:
        return (1 << 15); // T-15 = kCheckNames[15]（批量曝光项退回裸 param->Set）
    default:
        return 0;
    }
}

const char *mutation_desc(int n)
{
    switch (n)
    {
    case 1:
        return "删掉 query_dlss_optimal_range 里紧跟 set_typed(Width) 的观测宏";
    case 2:
        return "删掉 create_feature 里紧跟 set_tex<kParamColor> 的观测宏";
    case 3:
        return "armed 日志行把 ngxguard::kGuardWrapperCount 换成字面量 10";
    case 4:
        return "NgxBackend.cpp 末尾追加一个 if (raw == 4) 的函数";
    case 5:
        return "调用点去掉 ngx_param_map:: 前缀";
    case 6:
        return "NgxParamMap.cpp 再定义一份同名函数";
    case 7:
        return "CreateFeatureInputKey 加一个 bool zc 字段";
    case 8:
        return "一处调用点的 dw / dh 实参对调";
    case 9:
        return "后端注入本地 enum NgxProviderMode 副本";
    case 10:
        return "main 里注释掉一个用例调用";
    case 11:
        return "单测失败返回改成 return 0";
    case 12:
        return "定义侧形参 render_w / render_h 对调";
    case 13:
        return "CreateFeatureInputKey 加一个 std::uint64_t zc_probe 字段（类型不在早期白名单里）";
    case 14:
        return "shader_failure 发射点的 g_release_all.exchange(true) 改成 store(true)（日志会重复）";
    case 15:
        return "删掉放手块的一次性闸门 g_let_go_released = true;（每帧重复 Reset 池资源）";
    case 16:
        return "紧跟原调用行多复制一行 destroy_instance();（多出未登记的归还点）";
    case 17:
        return "块内 destroy_instance(); 挪到该块 return StepResult::Stop; 之后（归还挪出块）";
    case 18:
        return "删掉 if (!g_let_go_released) 守卫行（只有闸门赋值的那一层没了）";
    case 19:
        return "删掉内层 { 一行、保留 }（只有闸门赋值受 if 保护，调用每帧执行）";
    case 20:
        return "DispatchContext::dev 从 ComPtr<ID3D11Device> 退回裸指针（早退路径失去 RAII 释放）";
    case 21:
        return "后端插入一处 quality_from_ratio 调用（该名字重新出现在后端）";
    case 22:
        return "NgxParamMap.h 里把 perf_quality_for_create 的声明换成 inline 定义";
    case 23:
        return "NgxParamGuard.h 批量 set_raw_checked<kParamColor> 改成 kParamDepth（cur_key 行不动）";
    case 24:
        return "第 4 个 scope 文件里注释掉一个用例调用";
    case 25:
        return "create_feature 里插入一对未登记的 Set + 观测（kParamReset）";
    case 26:
        return "key 字段 create_flags 各处一致改名 create_flags_x（T-6 仍绿、T-16 红）";
    case 27:
        return "create_feature 内把 Width 那一对 Set + 观测整体改成 Height";
    case 28:
        return "ensure_init_publish 的签名改名成 ensure_init_publish2（6 个顶层签名只剩 5 个）";
    case 29:
        return "wrapper 的 InitContext ctx; 之后插 70 行注释（27+70 > 80 行上限）";
    case 30:
        return "把 F3 的 log_ngx_error 整段搬进 observe_raw_str 末尾（F3 内日志 0 处）";
    case 31:
        return "把 observe_proxy(obs, ctx.hit); 包进 if (ctx.obs.ok == 1) { ... }（缩进 4 → 8）";
    case 32:
        return "在 observe_proxy 前插一行 if (ctx.obs.ok == 1)（无花括号；缩进仍是 4）";
    case 33:
        return "在 observe_proxy 前插一行 do（无花括号；缩进仍是 4）";
    case 34:
        return "在 observe_proxy 前插一行 switch (ctx.obs.ok)（无花括号；缩进仍是 4）";
    case 35:
        return "步骤表里删掉 dispatch_step_shaders 一项";
    case 36:
        return "步骤表里交换 dispatch_step_feature 与 dispatch_step_shaders 两项";
    case 37:
        return "dispatch_step_shaders 的 return StepResult::Stop; 改成 Proceed";
    case 38:
        return "驱动里插一句 if (c.frame_count == 0) return false;";
    case 39:
        return "dispatch_step_prologue 改用裸 GetDevice + c.dev = raw_dev（二次 AddRef 泄漏）";
    case 40:
        return "把 dispatch_step_zerocopy 内的 #endif 挪到函数外";
    case 41:
        return "删掉 dispatch_step_instance 里的 c.dev.Reset();";
    case 42:
        return "填值点把 k.is_hdr 改名成结构体里没有的 k.is_hdrr";
    case 43:
        return "diag_check_create_params 里第一对回读（get_typed + 观测宏）整体改成 kParamReset";
    case 44:
        return "diag_check_create_params 里 PerfQualityValue 那一对回读整体改成 kParamSubrectWidth";
    case 45:
        return "删掉 dispatch 批量调用 set_frame_params_batch 之后的观测宏";
    case 46:
        return "NgxParamGuard.h 批量写入里 kParamExposureScale 的 set_raw_checked 退回裸 param->Set";
    default:
        return "?";
    }
}

// ===========================================================================
// 十九、fail-closed 五连的现场构造（临时目录，跑完即删）
// ===========================================================================
// 可执行文件自身所在目录：fail-closed 造临时目录的第三候选。main() 解析完参数后填，
//   空 = 取不到（argv[0] 缺失）。为什么要它：从任意 cwd 启动时前两个候选都可能不可写。
std::filesystem::path g_self_dir;

// 造一个可写的临时目录给 fail-closed 用。候选按序试：
//   ① 系统临时目录（CI / 普通机器）
//   ② 当前工作目录（ctest 的 cwd = 构建目录）
//   ③ 可执行文件自身所在目录（构建目录，① ② 都不可写时兜底）
//   ★ 必须有 ② ③：本机实测「在系统临时目录下 create_directories」返回 ec=5 Access is denied
//     （PowerShell 的 New-Item 同一个路径却能建 —— 说明是执行环境对**子进程**建的收紧，不是代码错）。
//     更狠的一种：以系统临时目录为 cwd 跑 --selfcheck 时 ① ② 都落在同一个只有读权限的目录，
//     三个 fail-closed 用例全部假红、EXIT=1（实测）。③ 把「产物所在目录」也纳入候选，堵掉这种。
//   全失败 ⇒ 返回空路径，调用方按 FAIL 处理（fail-closed：没有可写空间就说失败，不静默跳过）。
std::filesystem::path make_temp_dir(const char *leaf, std::string &err)
{
    std::vector<std::filesystem::path> bases;
    {
        std::error_code ec;
        const std::filesystem::path t = std::filesystem::temp_directory_path(ec);
        if (!ec)
            bases.push_back(t);
    }
    {
        std::error_code ec2;
        const std::filesystem::path c = std::filesystem::current_path(ec2);
        if (!ec2)
            bases.push_back(c);
    }
    if (!g_self_dir.empty())
        bases.push_back(g_self_dir);
    std::string tried;
    for (const std::filesystem::path &base : bases)
    {
        const std::filesystem::path p = base / leaf;
        std::error_code ec;
        std::filesystem::remove_all(p, ec);
        ec.clear();
        std::filesystem::create_directories(p, ec);
        if (!ec && std::filesystem::is_directory(p))
            return p;
        tried += " / " + p.string() + "（ec=" + std::to_string(ec.value()) + " " + ec.message() + "）";
    }
    err = "环境无可写目录（系统临时目录 / 当前工作目录 / 可执行文件目录都试过）:" + tried;
    return {};
}

bool write_source_file(const std::filesystem::path &dir, const char *rel,
                       const std::vector<std::string> &lines, std::string &err)
{
    const std::filesystem::path p = dir / rel;
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream o(p, std::ios::binary);
    if (!o)
    {
        err = "无法写入 " + p.string();
        return false;
    }
    for (const std::string &l : lines)
        o << l << "\n";
    return true;
}

// 断言「这个目录必须让 load_sources 失败，且错误信息里有期望片段」。
bool expect_load_failure(const std::filesystem::path &dir, const char *want1, const char *want2,
                         const char *label)
{
    Sources tmp;
    std::string err;
    if (load_sources(dir, tmp, err))
    {
        std::printf("  FAIL %s: 期望 FAIL，但读取成功了（fail-closed 失效）\n", label);
        return false;
    }
    if (!has(err, want1) || (want2 != nullptr && !has(err, want2)))
    {
        std::printf("  FAIL %s: 错误信息缺期望片段（want \"%s\"%s\"%s\"）实际: %s\n", label, want1,
                    want2 != nullptr ? " / " : "", want2 != nullptr ? want2 : "", err.c_str());
        return false;
    }
    std::printf("  PASS %s: %s\n", label, err.c_str());
    return true;
}

// ===========================================================================
// 二十、--selfcheck
// ===========================================================================
bool run_selfcheck(const std::filesystem::path &dir)
{
    int failures = 0;
    Sources real;
    std::string err;
    if (!load_sources(dir, real, err))
    {
        std::printf("FAIL [load] %s\n", err.c_str());
        std::printf("=== selfcheck: 1 failures ===\n");
        return false;
    }

    std::printf("--- 1) 真实源码（必须先全绿，否则下面的变异自证没有意义）---\n");
    Ctx c;
    const RunOutcome base = run_checks(real, c);
    for (int i = 0; i < kCheckCount; ++i)
        std::printf("  %-5s %s\n", kCheckNames[i], base.pass[i] ? "PASS" : "FAIL");
    bool base_ok = (c.fails == 0);
    for (int i = 0; i < kCheckCount; ++i)
    {
        if (!base.assigned[i] || !base.pass[i])
            base_ok = false;
    }
    if (!base_ok)
    {
        std::printf("  FAIL 真实源码上有判据失败或未赋值 ⇒ 先修真实源码（先绿后红，同色即判据无效）\n");
        ++failures;
    }

    std::printf("--- 2) %d 个内存变异（只改内存副本，不写盘）---\n", kMutationCount);
    for (int n = 1; n <= kMutationCount; ++n)
    {
        Sources mut = real;
        std::string merr;
        if (!apply_mutation(n, mut, merr))
        {
            std::printf("  FAIL N%d 施加变异失败: %s\n", n, merr.c_str());
            ++failures;
            continue;
        }
        if (!restrip(mut, merr))
        {
            std::printf("  FAIL N%d 变异后剥注释失败: %s\n", n, merr.c_str());
            ++failures;
            continue;
        }
        Ctx q;
        q.quiet = true;
        const RunOutcome out = run_checks(mut, q);
        const int got = mask_of(out);
        const int want = expected_red_mask(n);
        if (got == want)
        {
            std::printf("N%d caught by %s\n", n, mask_to_names(got).c_str());
        }
        else
        {
            std::printf("N%d MISMATCH expected [%s] got [%s]  (%s)\n", n, mask_to_names(want).c_str(),
                        mask_to_names(got).c_str(), mutation_desc(n));
            ++failures;
        }
    }

    std::printf("--- 3) fail-closed 五连 ---\n");
    {
        std::string terr;
        const std::filesystem::path empty_dir = make_temp_dir("ngx_shape_guard_f1", terr);
        if (empty_dir.empty())
        {
            std::printf("  FAIL F1: %s\n", terr.c_str());
            ++failures;
        }
        else
        {
            if (!expect_load_failure(empty_dir, "全部缺失", nullptr, "F1 空目录"))
                ++failures;
            std::error_code ec;
            std::filesystem::remove_all(empty_dir, ec);
        }
    }
    {
        std::string terr;
        const std::filesystem::path part = make_temp_dir("ngx_shape_guard_f2", terr);
        if (part.empty())
        {
            std::printf("  FAIL F2: %s\n", terr.c_str());
            ++failures;
        }
        else
        {
            bool wrote = true;
            for (int i = 0; i < kFileCount; ++i)
            {
                if (i == F_PARAMMAP_CPP)
                    continue; // 故意缺这一个
                if (!write_source_file(part, kFiles[i].rel, real.raw[i], terr))
                {
                    std::printf("  FAIL F2: %s\n", terr.c_str());
                    ++failures;
                    wrote = false;
                    break;
                }
            }
            if (wrote && !expect_load_failure(part, "NgxParamMap.cpp", "缺 1 个", "F2 缺一个文件"))
                ++failures;
            std::error_code ec;
            std::filesystem::remove_all(part, ec);
        }
    }
    {
        std::string terr;
        const std::filesystem::path trunc = make_temp_dir("ngx_shape_guard_f3", terr);
        if (trunc.empty())
        {
            std::printf("  FAIL F3: %s\n", terr.c_str());
            ++failures;
        }
        else
        {
            bool wrote = true;
            for (int i = 0; i < kFileCount; ++i)
            {
                std::vector<std::string> lines = real.raw[i];
                if (i == F_PARAMMAP_H && !lines.empty())
                    lines.pop_back(); // 故意删去末行尾锚 `} // namespace ngx_param_map`
                if (!write_source_file(trunc, kFiles[i].rel, lines, terr))
                {
                    std::printf("  FAIL F3: %s\n", terr.c_str());
                    ++failures;
                    wrote = false;
                    break;
                }
            }
            if (wrote && !expect_load_failure(trunc, "NgxParamMap.h", "尾锚", "F3 截断文件尾锚缺失"))
                ++failures;
            std::error_code ec;
            std::filesystem::remove_all(trunc, ec);
        }
    }
    {
        std::string terr;
        const std::filesystem::path wrong = make_temp_dir("ngx_shape_guard_f4", terr);
        if (wrong.empty())
        {
            std::printf("  FAIL F4: %s\n", terr.c_str());
            ++failures;
        }
        else
        {
            bool wrote = true;
            for (int i = 0; i < kFileCount; ++i)
            {
                std::vector<std::string> lines = real.raw[i];
                if (i == F_PARAMMAP_H)
                    lines = {"int unrelated_file_placeholder = 0;"}; // 替换无关内容
                if (!write_source_file(wrong, kFiles[i].rel, lines, terr))
                {
                    std::printf("  FAIL F4: %s\n", terr.c_str());
                    ++failures;
                    wrote = false;
                    break;
                }
            }
            if (wrote && !expect_load_failure(wrong, "NgxParamMap.h", "头锚", "F4 替换无关文件头锚缺失"))
                ++failures;
            std::error_code ec;
            std::filesystem::remove_all(wrong, ec);
        }
    }
    {
        std::string terr;
        const std::filesystem::path trailing = make_temp_dir("ngx_shape_guard_f5", terr);
        if (trailing.empty())
        {
            std::printf("  FAIL F5: %s\n", terr.c_str());
            ++failures;
        }
        else
        {
            bool wrote = true;
            for (int i = 0; i < kFileCount; ++i)
            {
                std::vector<std::string> lines = real.raw[i];
                if (i == F_PARAMMAP_H)
                {
                    for (int k = 0; k <= kTailMaxDistanceFromEof; ++k)
                        lines.push_back("// trailing_noise");
                }
                if (!write_source_file(trailing, kFiles[i].rel, lines, terr))
                {
                    std::printf("  FAIL F5: %s\n", terr.c_str());
                    ++failures;
                    wrote = false;
                    break;
                }
            }
            if (wrote &&
                !expect_load_failure(trailing, "NgxParamMap.h", "尾锚距文件末尾", "F5 尾锚距末尾超限"))
                ++failures;
            std::error_code ec;
            std::filesystem::remove_all(trailing, ec);
        }
    }

    std::printf("--- 4) T-8 期望值 ±1 标定（20 名 × 2 方向）---\n");
    {
        int bad = 0;
        for (int m = 0; m < kLogMarkerCount; ++m)
        {
            MarkerCounts up = default_marker_counts();
            up[static_cast<size_t>(m)] += 1;
            Ctx q1;
            q1.quiet = true;
            const bool up_pass = check_t8(real, up, q1);
            MarkerCounts down = default_marker_counts();
            down[static_cast<size_t>(m)] -= 1;
            Ctx q2;
            q2.quiet = true;
            const bool down_pass = check_t8(real, down, q2);
            if (up_pass || !down_pass)
            {
                std::printf("  FAIL T-8 标定 \"%s\": 基线 +1 应红(实际%s) / -1 应绿(实际%s)\n",
                            kLogMarkers[m].name, up_pass ? "绿" : "红", down_pass ? "绿" : "红");
                ++bad;
            }
        }
        if (bad == 0)
            std::printf("  PASS T-8 标定：20 个名字的基线 +1 全部变红、-1 全部保持绿\n");
        else
            failures += bad;
    }

    std::printf("--- 5) T-1 / T-2 「实测计数 +1」方向标定 ---\n");
    {
        Sources syn = real;
        syn.raw[F_BACKEND].push_back("    ngxguard::set_u32(p, NVSDK_NGX_Parameter_Width, 0, &gr);");
        syn.raw[F_BACKEND].push_back("    NGX_VT_GUARD_LOG(NVSDK_NGX_Parameter_Width, gr);");
        std::string serr;
        if (!restrip(syn, serr))
        {
            std::printf("  FAIL 计数 +1 标定: %s\n", serr.c_str());
            ++failures;
        }
        else
        {
            Ctx q;
            q.quiet = true;
            const bool t1_ok = check_t1(syn, q);
            const bool t2_ok = check_t2(syn, q);
            if (!t1_ok || !t2_ok)
            {
                std::printf("  FAIL 计数 +1 标定: 新增一对「调用 + 观测」后 %s 变红（pair 判据不该对上限敏感）\n",
                            !t1_ok ? "T-1" : "T-2");
                ++failures;
            }
            else
            {
                std::printf("  PASS 计数 +1 标定：新增一对「调用 + 观测」后 T-1 / T-2 仍绿\n");
            }
        }
    }

    // 第 6 节：T-4 对 static_assert 的豁免必须「既放行合法绑定、又不放过真违规」。
    //   ★ 两个子用例缺一不可：只测 6b（换序仍绿）证明不了 a4 还有效（把 a4 整条删掉也能绿）；
    //     只测 6a（真违规仍红）证明不了豁免生效（不豁免时 6b 必红，而 6a 照样红）。
    std::printf("--- 6) T-4 static_assert 豁免：真违规必须红、换序必须全绿 ---\n");
    {
        // 6a 运行时拿头文件常量做判定 ⇒ 只许红 T-4。
        //   这里的 kCalProbeConst 是**合成名字**，不必在 NgxFeatureGate.h 里存在：a4 只按
        //   「ngx_gate:: 前缀」判，不查符号是否存在。
        Sources v = real;
        v.raw[F_BACKEND].push_back(
            "static bool ngx_shape_guard_cal(unsigned raw) { return raw == ngx_gate::kCalProbeConst; }");
        std::string cal_err;
        if (!restrip(v, cal_err))
        {
            std::printf("  FAIL 6a 变异后剥注释失败: %s\n", cal_err.c_str());
            ++failures;
        }
        else
        {
            Ctx q;
            q.quiet = true;
            const int got = mask_of(run_checks(v, q));
            const int want = (1 << 4);
            if (got == want)
                std::printf("  PASS 6a 运行时拿 ngx_gate 常量比较 ⇒ 只红 T-4\n");
            else
            {
                std::printf("  FAIL 6a 期望只红 T-4，实际 [%s]\n", mask_to_names(got).c_str());
                ++failures;
            }
        }
    }
    {
        // 6b 把 static_assert 的两个操作数对调（让 ngx_gate 常量落到 == 右侧）⇒ 必须全绿。
        //   这正是审核复现的假红形态：未豁免时 a4 命中该行。
        Sources w = real;
        std::string cal_err;
        if (!replace_in_line(
                w.raw[F_BACKEND], "static_assert(ngx_gate::kAdapterUnsupported", nullptr,
                "static_assert(ngx_gate::kAdapterUnsupported",
                "static_assert(NVSDK_NGX_FeatureSupportResult_AdapterUnsupported == "
                "ngx_gate::kAdapterUnsupported,",
                cal_err))
        {
            std::printf("  FAIL 6b 施加换序失败: %s\n", cal_err.c_str());
            ++failures;
        }
        else if (!restrip(w, cal_err))
        {
            std::printf("  FAIL 6b 变异后剥注释失败: %s\n", cal_err.c_str());
            ++failures;
        }
        else
        {
            Ctx q;
            q.quiet = true;
            const int got = mask_of(run_checks(w, q));
            if (got == 0)
                std::printf("  PASS 6b static_assert 换序后仍全绿（a4 的 static_assert 豁免生效）\n");
            else
            {
                std::printf("  FAIL 6b 期望全绿，实际变红 [%s]\n", mask_to_names(got).c_str());
                ++failures;
            }
        }
    }

    // 第 7 节：T-12 的第二条腿（`if (!<变量>)` 条件）必须真的能打红。
    //   ★ N14 打红的是「exchange → store」这条腿；若只有 N14，把 c 整条删掉 T-12 照样会红 ⇒
    //     「删掉 if 条件」这个退化就永远证明不了能被抓住。两处腿缺一不可。
    std::printf("--- 7) T-12 的 if (!<变量>) 分量：删掉该条件行必须只红 T-12 ---\n");
    {
        Sources s7 = real;
        std::string s7_err;
        size_t gi = 0;
        if (!find_shader_emit_line(s7.raw[F_BACKEND], gi, s7_err))
        {
            std::printf("  FAIL 7 定位 exchange 守卫行失败: %s\n", s7_err.c_str());
            ++failures;
        }
        else if (gi + 1 >= s7.raw[F_BACKEND].size() ||
                 !has(s7.raw[F_BACKEND][gi + 1], "if (!already_released)"))
        {
            // 形态变了就要同步改这里：锚点找不到时**报失败**，不许静默跳过（否则这条标定变成空转）。
            std::printf("  FAIL 7 守卫行（第 %zu 行）下一行不是 if (!already_released)（实测: %s）\n", gi + 1,
                        gi + 1 < s7.raw[F_BACKEND].size() ? s7.raw[F_BACKEND][gi + 1].c_str() : "<越界>");
            ++failures;
        }
        else
        {
            s7.raw[F_BACKEND].erase(s7.raw[F_BACKEND].begin() + static_cast<long>(gi + 1));
            if (!restrip(s7, s7_err))
            {
                std::printf("  FAIL 7 变异后剥注释失败: %s\n", s7_err.c_str());
                ++failures;
            }
            else
            {
                Ctx q;
                q.quiet = true;
                const int got = mask_of(run_checks(s7, q));
                const int want = (1 << 12); // T-12
                if (got == want)
                    std::printf("  PASS 7 删掉 if (!already_released) ⇒ 只红 T-12（日志失去「首次」守卫）\n");
                else
                {
                    std::printf("  FAIL 7 期望只红 T-12，实际 [%s]\n", mask_to_names(got).c_str());
                    ++failures;
                }
            }
        }
    }

    // 第 8 节：T-16 的两条 fail-closed（作用域找不到 / 结构体被清空都必须红）。
    //   ★ 这两条与 N25/N26/N27 互补：那三个变异都在「解析成功」的前提下改登记表与源码的对应关系，
    //     证明不了「锚点消失时会怎样」—— 若判据在解析失败时静默返回 true，那三个变异仍然会红，
    //     但真实的锚点漂移就会变成假绿。
    std::printf("--- 8) T-16 fail-closed：作用域改名 / 结构体清空都必须红 ---\n");
    {
        Sources m8a = real;
        std::string e8a;
        if (!replace_in_line(m8a.raw[F_BACKEND], "static bool create_feature(", nullptr,
                             "static bool create_feature(", "static bool create_feature_p(", e8a))
        {
            std::printf("  FAIL T-16 fail-closed 8a 施加改名失败: %s\n", e8a.c_str());
            ++failures;
        }
        else if (!restrip(m8a, e8a))
        {
            std::printf("  FAIL T-16 fail-closed 8a 变异后剥注释失败: %s\n", e8a.c_str());
            ++failures;
        }
        else
        {
            Ctx q;
            q.quiet = true;
            if (!check_t16(m8a, q) && q.fails > 0)
                std::printf("  PASS T-16 fail-closed 8a 作用域改名后判据必须变红\n");
            else
            {
                std::printf("  FAIL T-16 fail-closed 8a 作用域改名后判据仍然绿（fail-closed 失效）\n");
                ++failures;
            }
        }
    }
    {
        Sources m8b = real;
        std::string e8b;
        size_t sb = 0;
        size_t se = 0;
        if (!find_create_key_struct_body(m8b.raw[F_PARAMMAP_H], sb, se, e8b))
        {
            std::printf("  FAIL T-16 fail-closed 8b 定位结构体失败: %s\n", e8b.c_str());
            ++failures;
        }
        else
        {
            // 删掉 struct 体内所有字段行（保留 struct 定义行与 };）。
            m8b.raw[F_PARAMMAP_H].erase(m8b.raw[F_PARAMMAP_H].begin() + static_cast<long>(sb) + 1,
                                        m8b.raw[F_PARAMMAP_H].begin() + static_cast<long>(se));
            if (!restrip(m8b, e8b))
            {
                std::printf("  FAIL T-16 fail-closed 8b 变异后剥注释失败: %s\n", e8b.c_str());
                ++failures;
            }
            else
            {
                Ctx q16;
                q16.quiet = true;
                Ctx q6;
                q6.quiet = true;
                const bool t16_red = !check_t16(m8b, q16) && q16.fails > 0;
                const bool t6_red = !check_t6(m8b, q6);
                if (t16_red && t6_red)
                    std::printf("  PASS T-16 fail-closed 8b 结构体清空后判据必须变红\n");
                else
                {
                    std::printf("  FAIL T-16 fail-closed 8b 结构体清空后 T-16=%s T-6=%s（都应红）\n",
                                t16_red ? "红" : "绿", t6_red ? "红" : "绿");
                    ++failures;
                }
            }
        }
    }

    // 第 9 节：T-9 分腿与 fail-closed 自证（9a..9e 逐一验证，避免单变异双禁令同生掩盖失效正则）。
    std::printf("--- 9) T-9 分腿与 fail-closed 自证（kProvider* / ProviderStage / helper / 权威定义缺失）---\n");
    {
        auto run_t9_inject = [&](const char *tag, const char *line_to_insert) {
            Sources syn = real;
            size_t idx = 0;
            std::string serr;
            if (!find_unique_line(syn.raw[F_BACKEND],
                                  "ngx_provider_pick::Mode g_provider_mode = ngx_provider_pick::Mode::Auto;",
                                  nullptr, idx, serr))
            {
                std::printf("  FAIL %s 找 g_provider_mode 声明失败: %s\n", tag, serr.c_str());
                ++failures;
                return;
            }
            syn.raw[F_BACKEND].insert(syn.raw[F_BACKEND].begin() + static_cast<long>(idx), line_to_insert);
            if (!restrip(syn, serr))
            {
                std::printf("  FAIL %s 剥注释失败: %s\n", tag, serr.c_str());
                ++failures;
                return;
            }
            Ctx q;
            q.quiet = true;
            const int got = mask_of(run_checks(syn, q));
            if (got == (1 << 9))
                std::printf("  PASS %s ⇒ 只红 T-9\n", tag);
            else
            {
                std::printf("  FAIL %s 期望只红 T-9，实际 [%s]\n", tag, mask_to_names(got).c_str());
                ++failures;
            }
        };
        run_t9_inject("9a 注入 kProviderExternal", "constexpr int kProviderExternal = 2;");
        run_t9_inject("9b 注入 ProviderStage", "enum class ProviderStage { ok };");
        run_t9_inject("9c 注入 provider_mode_name", "const char *provider_mode_name(int);");

        auto run_t9_remove_auth = [&](const char *tag, const char *from, const char *to) {
            Sources syn = real;
            std::string serr;
            if (!replace_in_line(syn.raw[F_PROVIDERPICK_H], from, nullptr, from, to, serr) || !restrip(syn, serr))
            {
                std::printf("  FAIL %s 施加变异失败: %s\n", tag, serr.c_str());
                ++failures;
                return;
            }
            Ctx q;
            q.quiet = true;
            if (!check_t9(syn, q))
                std::printf("  PASS %s ⇒ T-9 变红\n", tag);
            else
            {
                std::printf("  FAIL %s ⇒ T-9 仍绿（fail-closed 失效）\n", tag);
                ++failures;
            }
        };
        run_t9_remove_auth("9d 删 NgxProviderPick.h enum class Mode", "enum class Mode : std::int32_t",
                           "enum class ModeRemoved : std::int32_t");
        run_t9_remove_auth("9e 删 NgxProviderPick.h enum class RegistryStage",
                           "enum class RegistryStage : std::int32_t",
                           "enum class RegistryStageRemoved : std::int32_t");
    }

    std::printf("=== selfcheck: %d failures ===\n", failures);
    if (failures == 0)
        std::printf("ALL PASS\n");
    return failures == 0;
}

// ===========================================================================
// 二十一、普通模式
// ===========================================================================
bool run_normal(const std::filesystem::path &dir)
{
    Sources src;
    std::string err;
    if (!load_sources(dir, src, err))
    {
        std::printf("FAIL [load] %s\n", err.c_str());
        std::printf("=== 0 checks, 1 failures ===\n");
        return false;
    }
    Ctx c;
    const RunOutcome out = run_checks(src, c);
    int failures = c.fails;
    std::printf("--- 判据汇总 ---\n");
    for (int i = 0; i < kCheckCount; ++i)
    {
        if (!out.assigned[i] || !out.pass[i])
        {
            std::printf("  %-5s FAIL%s\n", kCheckNames[i],
                        out.assigned[i] ? "" : "（未赋值）");
            ++failures;
        }
        else
            std::printf("  %-5s PASS\n", kCheckNames[i]);
    }
    std::printf("=== %d checks, %d failures ===\n", kCheckCount, failures);
    if (c.fails != 0)
        std::printf("明细失败 %d 条（可能来自同一条判据），已计入上面的 failures\n", c.fails);
    if (failures == 0)
        std::printf("ALL PASS\n");
    return failures == 0;
}

// ===========================================================================
// 二十二、--lexselftest：剥注释器的 9 个样例（4b 与 7 成对）
//
// 成对的意思：同一个字面文本在**字符串内**必须保留、在**字符串外**必须 FAIL。
// 只测其中一边等于没测 —— 只在字符串内测，剥注释器根本不用区分两种情形也能过。
// ===========================================================================
bool run_lexselftest()
{
    int cases = 0;
    int fails = 0;

    auto report = [&](const char *name, bool ok, const std::string &detail) {
        ++cases;
        if (ok)
        {
            std::printf("  PASS lex %s\n", name);
            return true;
        }
        ++fails;
        std::printf("  FAIL lex %s: %s\n", name, detail.c_str());
        return false;
    };

    // 1) 行注释整行被剥掉
    {
        std::vector<std::string> raw = {"// ngxguard::set_tex(x)"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 1 && !has(out[0], "ngxguard");
        report("1 行注释整行剥掉", ok, "剥后仍含 ngxguard: " + (out.empty() ? std::string("<空>") : out[0]));
    }
    // 2) 行内块注释被剥掉、两侧代码保留
    {
        std::vector<std::string> raw = {"/* a */ code();"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 1 && trim_copy(out[0]) == "code();";
        report("2 行内块注释剥掉", ok,
               "剥后=" + (out.empty() ? std::string("<空>") : trim_copy(out[0])) + " 期望 code();");
    }
    // 3) 跨行块注释：换行必须保留（否则报错行号全错）
    {
        std::vector<std::string> raw = {"/* a", "b */ code();"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 2 && is_blank(out[0]) &&
                        trim_copy(out[1]) == "code();";
        report("3 跨行块注释保留换行", ok, "out[0]/out[1] 与期望不符");
    }
    // 4) 字符串里的注释符不得吃掉后续代码
    {
        std::vector<std::string> raw = {"log(L\"http://x\");"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 1 && out[0] == raw[0];
        report("4 字符串里的双斜杠保留", ok,
               "剥后=" + (out.empty() ? std::string("<空>") : out[0]) + " 期望与原文逐字节相同");
    }
    // 4b) 成对：R"( 在字符串内必须保留；在字符串外必须 FAIL
    {
        std::vector<std::string> raw = {"log(L\"see R\"(x) form\");"};   // 注意：双引号在字符串内是转义写法
        std::vector<std::string> in_str;
        std::string in_err;
        const bool in_ok = strip_comments(raw, in_str, in_err) && in_str.size() == 1 && in_str[0] == raw[0];
        report("4b-1 字符串内的 R 加括号保留", in_ok,
               "剥后=" + (in_str.empty() ? std::string("<空>") : in_str[0]));

        std::vector<std::string> raw2 = {"const char *p = R\"(x)\";"};
        std::vector<std::string> out2;
        std::string err2;
        const bool fail_ok = !strip_comments(raw2, out2, err2) && has(err2, "第 1 行");
        report("4b-2 字符串外的原始字符串必须 FAIL", fail_ok, "err=" + err2);
    }
    // 5) 转义双引号后面的双斜杠仍属字符串内容
    {
        std::vector<std::string> raw = {"log(L\"a\\\"//b\");"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 1 && out[0] == raw[0];
        report("5 转义双引号后的双斜杠保留", ok,
               "剥后=" + (out.empty() ? std::string("<空>") : out[0]));
    }
    // 6) 字符字面量里的斜杠不得被当成注释起点
    {
        std::vector<std::string> raw = {"char c = '/';"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 1 && has(out[0], "'/'");
        report("6 字符字面量里的斜杠保留", ok, "剥后=" + (out.empty() ? std::string("<空>") : out[0]));
    }
    // 7) 裸原始字符串必须 FAIL（与 4b-2 成对：一处是字符串内、一处是字符串外）
    {
        std::vector<std::string> raw = {"R\"(x)\""};
        std::vector<std::string> out;
        std::string err;
        const bool ok = !strip_comments(raw, out, err) && has(err, "第 1 行");
        report("7 裸原始字符串必须 FAIL", ok, "err=" + err);
    }
    // 8) 中文行注释被剥掉、下一行不受影响
    {
        std::vector<std::string> raw = {"// 守卫：不要退化", "code();"};
        std::vector<std::string> out;
        std::string err;
        const bool ok = strip_comments(raw, out, err) && out.size() == 2 && is_blank(out[0]) &&
                        trim_copy(out[1]) == "code();";
        report("8 中文行注释剥掉", ok, "out[0]/out[1] 与期望不符");
    }

    std::printf("=== lexselftest: %d cases, %d failures ===\n", cases, fails);
    if (fails == 0)
        std::printf("ALL PASS\n");
    return fails == 0;
}

} // namespace

int main(int argc, char **argv)
{
    std::printf("=== NgxShapeGuardTest ===\n");
    if (argc > 0 && argv[0] != nullptr && argv[0][0] != '\0')
    {
        std::error_code ec;
        const std::filesystem::path self = std::filesystem::absolute(std::filesystem::path(argv[0]), ec);
        if (!ec)
            g_self_dir = self.parent_path();
    }
    bool want_selfcheck = false;
    bool want_lexselftest = false;
    std::string dir_arg;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = (argv[i] != nullptr) ? argv[i] : "";
        if (a == "--selfcheck")
            want_selfcheck = true;
        else if (a == "--lexselftest")
            want_lexselftest = true;
        else if (!a.empty() && a[0] != '-')
        {
            if (dir_arg.empty())
                dir_arg = a;
            else
                std::printf("warning: 多余的参数被忽略: %s\n", a.c_str());
        }
        else
            std::printf("warning: 未知参数被忽略: %s\n", a.c_str());
    }

    if (want_lexselftest)
        return run_lexselftest() ? 0 : 1;

    std::filesystem::path dir;
    std::string how;
    std::string err;
    if (!resolve_source_dir(dir_arg, dir, how, err))
    {
        std::printf("FAIL [source-dir] %s\n", err.c_str());
        std::printf("=== 1 failures ===\n");
        return 1;
    }
    std::printf("源码目录 = %s（来源: %s）\n", dir.string().c_str(), how.c_str());

    const bool ok = want_selfcheck ? run_selfcheck(dir) : run_normal(dir);
    return ok ? 0 : 1;
}

