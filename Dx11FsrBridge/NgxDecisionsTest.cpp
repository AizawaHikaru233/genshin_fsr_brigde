// NgxDecisionsTest.cpp —— 纯决策层 ngx_decide 的宿主测试（零依赖：无 D3D11 设备 / 无游戏进程 / 无 NGX SDK）。
//
// 证据上限：只看源码文本、只调纯函数，没有设备、没有游戏 ⇒ 最好证据是 E1。它**不能**证明真机 fact
//   （HDR 缓存 / OM 绑定 / 设备指针）采得对、日志真被打印（这里只判源码文本形状）、每帧额外代价。
// 行段标签约定：`4c30041+5b:NNNN` 里的 `+5b` 指「5b 批次把 dispatch 拆成 12 个步骤函数（dispatch_step_*）
//   之后的行号」，`4c30041` 是这次拆分之前的基线提交；读者不必查外部资料即可按此自解。
//
// 三条入口契约（缺一条这个测试就等于没有）：
//   ① 缺源码目录 ⇒ 打印 usage 并 return 1；不许静默跑 0 个用例报 cases=0 failures=0（那是永不变红的绿）。
//   ② 给目录、给目录 + --all，两种调用都必须 ALL PASS 且退出码 0。
//   ③ CMake 的 add_test 必须把源码目录当实参传进来；否则 ctest 因 ① 直接红（设计行为）。
//
// 两组判据（都只读源码文本，不碰运行时）：
//
//   L2 —— 纯层头的洁净性 + 完整性（扫 NgxDecisions.h 剥注释后的全文件）。fail-closed：文件缺失 /
//     打不开 / 空文件 / 头尾结构锚不唯一或倒序 / 尾锚距末尾超限 / 注释未闭合 / 出现 R"( / 括号不配平 ⇒ 一律红，
//     绝不「0 命中 ⇒ 通过」（AGENTS.md §三 #24）：
//     L2-1 #include ⊆ 纯枚举/常量头白名单，且 == 本批期望 {<cstdint>}；
//     L2-2 禁令词逐个 0 命中（log_ngx / L" / std::string / std::wstring / std::atomic / GetTickCount /
//          qpc_us / Sleep( / ffx12:: / ID3D11 / IDXGI / new / malloc / throw）；
//     L2-3 零全局前缀标识符（g_ + 小写且词首 ⇒ cfg_hdr 不算）；L2-4 零 static 可变状态（const 不算）；
//     L2-5 每个函数定义都显式写 inline（constexpr 的隐式内联不算）；
//     L2-6 纯层函数清单：头文件定义数 == 清单条数，且 stripped 里 inline 关键字出现次数 ==
//          函数清单条数 + 已登记的 inline 常量条数（A-4 起；常量声明文本逐条恰好命中 1 次）；
//     L2-7 同行写 { 的函数定义 0 命中（AGENTS.md §二.1 要求左大括号独立成行；判据保守，控制语句
//          与 lambda 不误杀 —— 这一条专堵「不写 inline 的同行 { 定义两边都看不见 ⇒ 全绿」）。
//     ★ 每条「必须 0 命中」的判据都配正对照：同一检测器喂已知含违规的合成文本必须报出来 —— 否则坏掉的
//       检测器与满分判据输出完全一样（「把检查通过当成内容正确」是本项目高频失误形态，§三 #21）。
//
//   L1 —— 副作用账本（计划 §C-4 的 E-2 / E-3 段；--ledger 与 --all 启用）。每条 = (候选 id, 旧代码
//     行段, 有副作用语句的可识别子串, 出现次数, 相对顺序)，扫**当前** NgxBackend.cpp（只读，生产文件
//     一行不动）剥注释后的文本：逐条断言子串出现次数**恰好等于**登记值、首次命中的相对顺序不倒退。
//     为什么必须是「恰好等于」而不是「≥」：把 exchange 换成 store 会让日志从 1 条变 2 条，计数只少不多
//     —— ≥ 反而更绿（计划 §C-4 已写明 2a 的 T-8 抓不到这一类）。
//     A-1 起账本有真实条目（判据整块 + 来源串产出点，共 2 条；原第 3 条钉 g_hdr 回写，已随 2026-12-05 死状态清理删除）；
//     A-3 再追加 3 条站点级条目钉住「两个 ffx12:: accessor 的读数不搬进纯层」（三个读取站点各 1 次、逐站点钉住）
//     （这条硬边界此前零机械判据）；A-4 追加 10 条钉「失败记录 / 清锁重试两组动作不搬 + 两条日志标记 +
//     两个纯函数的唯一调用点（后者连 if 使用点一起钉）+ 壳侧 key_equal 派生 / now_ms / 调用实参三处接线 +
//     now_key 的读数条件整块」（否则「纯函数写成死代码」「壳还在用旧判据」「guard 被删/取反仍多读一次」都全绿）；
//     A-5 追加 **7** 条钉「六项尺寸/格式比较整块（纯层矩阵永远看不见它）/
//     feature+池纹理判空整块（reactive 按 g_use_reactive 条件化）/ 纯函数唯一调用点 / 同 key 动作块 / InstReuseSkip 连模板实参 / 跨 key
//     复用路前两行 / 复用必补 Reset 的后三行（first+tick+prev_key 三行整块）」——否则「纯层全绿、壳侧
//     比错字段」「日志槽被换掉」「复用不补 Reset（画面层，日志看不出）」都全绿；A-6 追加 **14** 条钉
//     「三个 D3D 判定函数的定义+调用点计数（3/3/2）/ 复位四行 ×2 站点 / 四个廉价读各一次 / 纯函数调用点
//     ×2 / 三个纯指针 fact 整块 / 颜色方向 && 短路块 / OM 查询唯一调用点 / 输出方向 && 短路块连
//     zc_decide_dir 的字面量 false」——否则「求值体被搬进纯层（每帧多出 D3D 调用）」「第二次调用被删
//     （null/same_tex 判据变死代码）」「输出方向悄悄开始传 true」都全绿；空表阶段的自证机制保留 ⇒
//     --ledger-selftest 用内存变异 + 落盘副本证明同一套判据
//     会红（基线正对照 / 次数 +1 / 子串改成不存在的串 / 换不含该串的文件 / 两条顺序对调 / criteria
//     非法 / 同一 stmt 重复认领），任一条「期望红却全绿」即 FAIL。
//     **源文件身份**（--ledger / --all / --ledger-selftest 读源文件后都先过）：剥注释后非空，且 4 条
//     结构锚（namespace ngx { / guarded_destroy / dispatch_step_eval / should_release_all）在剥注释文本上
//     各恰好命中 1 次并保持递增顺序，另有未剥注释尾锚 `} // namespace ngx` 恰好命中 1 次且距末尾 ≤ 10 行
//     （与头锚有序）。为什么：避免「截断 / 空文件 / 换错文件」在账本里产生假绿或漏掉末尾函数。
//     ⇒ L1 的 fail-closed 靠「非空校验 + 4 条有序结构锚 + 末尾 10 行内尾锚」，不依赖易漂移的精确物理行数。
//   A-3 位图矩阵：8 格穷举（2 is_hdr × 2 depth_inverted × 2 mv_jittered）。每格比**两个**期望：
//     oracle（旧 if 链，用 kFlagsInput* 常量拼）与字面量（1u/2u/4u 拼）—— 只比 oracle 时常量被
//     整体改错会让两边一起错 ⇒ 恒绿（AGENTS.md §三 #21）。A-3-pin 再独立钉三个常量的位值与
//     0x0 / 0x7 两个边界。
//   A-4 重试矩阵：120 格（5 rc × 2 key_valid × 2 key_equal × 6 组时间戳）。每格比**三件事**：
//     is_retry_eligible_rc 自身 / should_retry_create 自身 / 二者 AND 的复合值 —— 只比复合会放过
//     「两个函数各错一半、复合恰好相同」；oracle 的阈值写**字面量 2000**（引常量会让「两边一起改」全绿），
//     A-4-pin 再钉常量 == 2000 与 T+1999 / T+2000 / 64 位回绕（0, UINT64_MAX）三个边界。
//   A-5 复用矩阵：22 行 strength-2 覆盖表（覆盖**壳侧 6 维事实域** 320 格的 116 个 pair）+ 8 例定向，
//     共 30 例。★ 必须知道的两件事：① 22 行走不到 CrossReuse / CrossReuseKeepFailLatch / CrossReuseSkipResources
//     三个出口（7 维 640 格穷举证明 CrossReuse=2 / KeepFailLatch=1 / SkipResources=17），定向 8 例就是这三个
//     出口的唯一证人；② geom 4 档 / pool 5 档在进纯层前压成 2 个 bool ⇒ 30 例落到纯层只有 26 个不同的 7-bool 元组，
//     不许说成「30 个不同决策」（计划 §C-3.7 的两种形态）。
//   A-6 零拷贝矩阵：40 格 = 配置闸门 16（2^4；每格断言返回的 ZcConfigGate **恰好等于第一个不满足的闸门** ⇒
//     短路次序守恒）+ 空/同纹理 8（2^3；`||` 的三种「至少一个为空」组合 + same_tex 单独一格，两者同时
//     为 true 的格保留以断言 ⑤ 先于 ⑥）+ 方向 16（= 8 格 3-bool 纯层覆盖 × 2 个调用点）。每格比
//     **两个**期望：oracle（旧 zc_evaluate 逐行转录）与字面量表（两条独立见证；只比 oracle 时
//     「oracle 与实现一起被改宽」仍全绿）。
//     ★ 口径（计划 §C-3.6 的 R-T 段）：数字是 40，但**不是**「40 个不同的纯层决策组合」—— 纯层真覆盖
//     只有 24 格（16 + 8），后 16 格是「8 格 × 2 个调用点」，第二组 8 格是**重放**（调用点接线），只为
//     让账本对上壳侧两个 inst.zc_reason_* 写入点。输出方向的 in_om_set=true 那一格按纯层语义期望
//     om_bound，登记为**防御性输入**、不得当活证据；「壳对输出恒传 false」是 E0 / 代码审核（账本第
//     ⑩ 条钉那一行实参），夹具不断言。
//   --selfcheck 变异自证：A-1 两条 + A-3 四条 + A-4 五条 + A-5 十一条 + A-6 二十一条（共 43 条）内存变异副本
//     必须被各自的矩阵抓红（A-3-M3/M4、A-4-M3/M4/M5 直接改 NgxBackend.cpp 的剥注释文本、
//     走账本判据），且红行带
//     field / expected / actual / input 四要素（不放宽成「只要红了就算」）。

#include "NgxDecisions.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace
{

struct Ctx
{
    int fails = 0;

    void note(const std::string &s) const
    {
        std::printf("%s\n", s.c_str());
    }

    void bad(const char *id, const std::string &s)
    {
        ++fails;
        std::printf("  FAIL %s: %s\n", id, s.c_str());
    }

    // 计划 §C-4 要求 E-1 失败行形如 `FAIL cand=A-1 field=… expected=… actual=… input={…}`：
    //   四个要素缺一不可，故这里不再套 `id: ` 前缀（id 已写在 cand= 里）。
    void bad_line(const std::string &s)
    {
        ++fails;
        std::printf("  FAIL %s\n", s.c_str());
    }
};

bool is_word_char(char ch)
{
    return ch == '_' || (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

std::string trim_copy(const std::string &s)
{
    size_t b = 0;
    size_t e = s.size();
    while (b < e && std::strchr(" \t\r", s[b]) != nullptr)
        ++b;
    while (e > b && std::strchr(" \t\r", s[e - 1]) != nullptr)
        --e;
    return s.substr(b, e - b);
}

size_t count_sub(const std::string &s, const char *needle)
{
    const size_t n = std::strlen(needle);
    size_t hits = 0;
    if (n == 0)
        return 0;
    for (size_t pos = s.find(needle); pos != std::string::npos; pos = s.find(needle, pos + n))
        ++hits;
    return hits;
}

// 标识符边界计数。用于 new / malloc / throw / inline：否则 renewal、newline 会假红，而假红会逼人把判据
//   改松（比漏判更糟）。
size_t count_word(const std::string &s, const char *needle)
{
    const size_t n = std::strlen(needle);
    size_t hits = 0;
    if (n == 0)
        return 0;
    for (size_t pos = s.find(needle); pos != std::string::npos; pos = s.find(needle, pos + n))
    {
        const bool head = (pos == 0) || !is_word_char(s[pos - 1]);
        const bool tail = (pos + n >= s.size()) || !is_word_char(s[pos + n]);
        hits += (head && tail) ? 1 : 0;
    }
    return hits;
}

// 全局前缀标识符：g_ 后紧跟小写字母，且 g 在词首。要求词首的理由：入参可能叫 cfg_hdr / msg_pool，
//   见到 g_ 就判红属误伤。
size_t count_globals(const std::string &s)
{
    size_t hits = 0;
    for (size_t i = 0; i + 2 < s.size(); ++i)
    {
        const bool head = (i == 0) || !is_word_char(s[i - 1]);
        if (head && s[i] == 'g' && s[i + 1] == '_' && s[i + 2] >= 'a' && s[i + 2] <= 'z')
            ++hits;
    }
    return hits;
}

// static 可变状态：static 后接空白、且首个非空白字符不是 c（c 覆盖 const / constexpr）才算命中；
//   static_assert 中间没有空白，天然不命中 ⇒「常量可以、跨调用记忆不行」这条界线可机械判定。
size_t count_static_mutable(const std::string &s)
{
    size_t hits = 0;
    for (size_t pos = s.find("static"); pos != std::string::npos; pos = s.find("static", pos + 6))
    {
        if ((pos > 0 && is_word_char(s[pos - 1])))
            continue;
        size_t j = pos + 6;
        if (j >= s.size() || (s[j] != ' ' && s[j] != '\t'))
            continue;
        while (j < s.size() && (s[j] == ' ' || s[j] == '\t'))
            ++j;
        if (j >= s.size() || s[j] != 'c')
            ++hits;
    }
    return hits;
}

constexpr size_t kTailMaxDistanceFromEof = 10;

// 单一坐标系辅助（AGENTS.md §三 #31）：所有基于 raw_joined 的「距末尾行数」统一用这两支函数计算，
//   避免把剥注释后 pop_back() 的 lines.size() 与 raw_joined 字节位置混用导致差 1 或无符号下溢。
size_t raw_line_count(const std::string &text)
{
    if (text.empty())
        return 0;
    size_t n = static_cast<size_t>(std::count(text.begin(), text.end(), '\n'));
    if (text.back() != '\n')
        ++n;
    return n;
}

size_t line_number_at(const std::string &text, size_t pos)
{
    const size_t bound = (pos <= text.size()) ? pos : text.size();
    return 1 + static_cast<size_t>(std::count(text.begin(), text.begin() + static_cast<long>(bound), '\n'));
}

// 读文件 + 剥注释 + 切行，一次做完（三者必须共用同一份文本，否则行号对不上，报错指错地方）。
// 剥注释：双斜杠到行尾、斜杠星号到星号斜杠。为什么不做字面量状态机：纯层当前没有字符串字面量（只有
//   static_assert 的中文消息）；**引入字面量的批次必须同步本节**，并确认这些串内不含 // 与 R"( —— 含则
//   剥注释会改写字面量内容，所有文本判据一起被骗过去。两条兜底并存：
//   ① 剥注释前先查 R"(，命中即 fail-closed 报错：raw string 里可以藏 // 与 /*，「按行找注释」的扫描对
//      它不是真扫描（计划 F3 的同一条规则）；
//   ② 剥完后引号必须成偶数：奇数说明存在跨行字面量，上述前提不成立。
//   raw_joined 是**未剥注释**的原文：结构锚点要打在原文上（命名空间闭合行带行尾注释，剥完只剩 }，不唯一）。
//   逐物理行处理 ⇒ 行号不偏。
bool load_text(const std::string &path, std::vector<std::string> &lines, std::string &joined,
               std::string &raw_joined, std::string &err)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        err = "无法打开 " + path;
        return false;
    }
    const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const size_t raw_str = raw.find("R\"(");
    if (raw_str != std::string::npos)
    {
        size_t line_no = 1;
        for (size_t k = 0; k < raw_str; ++k)
            line_no += (raw[k] == '\n') ? 1 : 0;
        err = "第 " + std::to_string(line_no) +
              " 行出现 R\"(：raw string 里可以藏 // 与 /*，剥注释后的文本不可信 ⇒ 一律报错（fail-closed）";
        return false;
    }
    raw_joined.clear();
    for (char ch : raw)
    {
        if (ch != '\r')
            raw_joined.push_back(ch);
    }
    lines.assign(1, std::string());
    bool block = false;
    for (size_t i = 0; i < raw.size(); ++i)
    {
        const char ch = raw[i];
        if (block)
        {
            if (ch == '*' && i + 1 < raw.size() && raw[i + 1] == '/')
            {
                block = false;
                ++i;
            }
            else if (ch == '\n')
                lines.push_back(std::string());
            continue;
        }
        if (ch == '/' && i + 1 < raw.size() && raw[i + 1] == '/')
        {
            while (i < raw.size() && raw[i] != '\n')
                ++i;
            if (i < raw.size())
                lines.push_back(std::string());
            continue;
        }
        if (ch == '/' && i + 1 < raw.size() && raw[i + 1] == '*')
        {
            block = true;
            ++i;
            continue;
        }
        if (ch == '\n')
            lines.push_back(std::string());
        else if (ch != '\r')
            lines.back().push_back(ch);
    }
    // 文件以换行结尾时不产生额外空行（与 git show 的行数口径一致）。
    if (!lines.empty() && lines.back().empty())
        lines.pop_back();
    joined.clear();
    for (const std::string &s : lines)
    {
        joined += s;
        joined += '\n';
    }
    if (block)
    {
        err = "注释未闭合（/* 没等到 */）：剥注释后的文本不可信，判据一律不作数";
        return false;
    }
    if (count_sub(joined, "\"") % 2 != 0)
    {
        err = "剥注释后引号数为奇数：说明「纯层没有跨行字符串字面量」这个前提不成立（fail-closed）";
        return false;
    }
    return true;
}

const char *kHeaderRel = "NgxDecisions.h";

// 结构锚：替代易漂移的精确行数基线。两条锚各取「必须恰好出现 1 次」的唯一子串，打在**未剥注释**的原文上：
//   ① 最后一条 static_assert 的完整签名（截断会最先丢掉它）；
//   ② 命名空间闭合行（证明文件在正确的位置收尾，且必须在文件末尾 10 行内）。
// 第 ② 条带行尾注释 ⇒ 剥注释后只剩 }、不唯一，所以锚点必须对 raw_joined 判，这也是 load_text
// 多返回一份 raw_joined 的主要理由之一。
struct AnchorSpec
{
    const char *id;
    const char *needle;
};

const AnchorSpec kHeaderAnchors[] = {
    {"L2-load-a", "static_assert(sizeof(std::uint32_t) == sizeof(unsigned),"},
    {"L2-load-b", "} // namespace ngx_decide"},
};
constexpr size_t kAnchorCount = sizeof(kHeaderAnchors) / sizeof(kHeaderAnchors[0]);

// 白名单 = 允许出现的上限；期望集合 = 本批必须恰好等于的集合。两者分开：白名单要提前把下批打算用的
//   纯枚举头写进去（免得每批改判据逻辑），而期望集合一旦放宽，「顺手加了个接口头」就会静默变绿。
const char *kIncludeWhitelist[] = {"<cstdint>"};
constexpr size_t kWhitelistCount = sizeof(kIncludeWhitelist) / sizeof(kIncludeWhitelist[0]);
const char *kIncludeExpected[] = {"<cstdint>"};
constexpr size_t kExpectedCount = sizeof(kIncludeExpected) / sizeof(kIncludeExpected[0]);

// 禁令词表。word=true 的按标识符边界计（避免 renewal / newline 假红），其余按子串计。
struct BanSpec
{
    const char *id;
    const char *needle;
    bool word;
};

const BanSpec kBans[] = {
    {"L2-2a", "log_ngx", false},      {"L2-2b", "L\"", false},          {"L2-2c", "std::string", false},
    {"L2-2d", "std::wstring", false}, {"L2-2e", "std::atomic", false},  {"L2-2f", "GetTickCount", false},
    {"L2-2g", "qpc_us", false},       {"L2-2h", "Sleep(", false},       {"L2-2i", "ffx12::", false},
    {"L2-2j", "ID3D11", false},       {"L2-2k", "IDXGI", false},        {"L2-2l", "new", true},
    {"L2-2m", "malloc", true},        {"L2-2n", "throw", true},
};
constexpr size_t kBanCount = sizeof(kBans) / sizeof(kBans[0]);

size_t count_ban(const BanSpec &spec, const std::string &text)
{
    return spec.word ? count_word(text, spec.needle) : count_sub(text, spec.needle);
}

struct IncludeRef
{
    size_t line = 0;
    std::string token;
};

bool in_list(const char *const *list, size_t count, const std::string &token)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (token == list[i])
            return true;
    }
    return false;
}

// 手写抽 #include，不用 std::regex：正则写坏时会抛异常，而这里的失败形态更怕「抽不到 ⇒ 0 命中 ⇒ 通过」；
//   抽不到由「期望集合必须命中 1 次」兜底。
std::vector<IncludeRef> collect_includes(const std::vector<std::string> &lines)
{
    std::vector<IncludeRef> out;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const std::string t = trim_copy(lines[i]);
        if (t.compare(0, 8, "#include") != 0)
            continue;
        const std::string rest = trim_copy(t.substr(8));
        if (rest.empty() || (rest[0] != '<' && rest[0] != '"'))
            continue;
        const size_t end = rest.find((rest[0] == '<') ? '>' : '"', 1);
        if (end != std::string::npos)
            out.push_back({i + 1, rest.substr(0, end + 1)});
    }
    return out;
}

// 函数定义检测。本仓库风格要求左大括号独立成行（AGENTS.md §二.1）⇒ 定义形态 =「以 ) 结尾的签名行 +
//   紧随的非空行恰为 {」，再排除控制流（if / while / for …）与 static_assert（行尾是 ;）。inline 在本行
//   及之前 3 行内找。宽口径会把每个 if 都报成函数，故刻意窄。
// 已知局限（**不要读成「漏一个就红」**）：多行签名与同行写 { 的定义认不出 ——
//   · 多行签名：本检测器报错（fail-closed，宁可红）；
//   · 同行写 {：本检测器**看不见**，由两道兜底：① L2-7（同行写 { 的函数定义 ⇒ 红，与是否 inline
//     无关）；②「stripped 里 inline 关键字出现次数 == 已登记的清单条数」（写了 inline 就会被数到）。
//   ⚠️ ②的**前提是「该函数已登记进清单」**：漏登记时两边可能同时少一个（0 == 0 全绿）——这正是
//   审核实测 Z5（不写 inline 的同行 { 定义 ⇒ cases=0 / failures=0 / ALL PASS）为什么要补 L2-7。
//   「新增决策函数必须登记」这条纪律由 §C-4 的 L1 副作用账本与独立审核负责，不是本检测器能证明的东西。
std::vector<size_t> find_function_defs(const std::vector<std::string> &lines, std::vector<bool> &has_inline,
                                       std::string &err)
{
    static const char *kControl[] = {"if", "else", "for", "while", "switch", "do", "catch", "static_assert"};
    std::vector<size_t> out;
    has_inline.clear();
    for (size_t i = 0; i + 1 < lines.size(); ++i)
    {
        const std::string t = trim_copy(lines[i]);
        if (t.empty() || t.back() != ')')
            continue;
        if (t.find('(') == std::string::npos)
        {
            err = "第 " + std::to_string(i + 1) + " 行以 ) 结尾但本行没有 (：疑似多行签名，本检测器只认单行"
                  "签名 ⇒ 报错而不是静默当成「没有定义」（fail-closed）";
            return out;
        }
        int depth = 0;
        for (char ch : t)
            depth += (ch == '(') ? 1 : ((ch == ')') ? -1 : 0);
        if (depth != 0)
        {
            err = "第 " + std::to_string(i + 1) + " 行括号不配平：剥注释后的文本不可信";
            return out;
        }
        const size_t sp = t.find_first_of(" \t(");
        const std::string head = (sp == std::string::npos) ? t : t.substr(0, sp);
        bool control = false;
        for (const char *w : kControl)
            control = control || (head == w);
        if (control)
            continue;
        size_t next = i + 1;
        while (next < lines.size() && trim_copy(lines[next]).empty())
            ++next;
        if (next >= lines.size() || trim_copy(lines[next]) != "{")
            continue;
        bool inl = false;
        for (size_t k = (i >= 3) ? i - 3 : 0; k <= i; ++k)
            inl = inl || (count_word(lines[k], "inline") > 0);
        out.push_back(i + 1);
        has_inline.push_back(inl);
        i = next;
    }
    return out;
}

// L2-7：函数式定义却把左大括号写在同一行（AGENTS.md §二.1 要求独立成行）。
//   为什么必须有：find_function_defs 只认「) 结尾 + 下一行 {」，同行写 { 时它看不见；若该函数又
//   没写 inline（L2-6 的 inline 计数也数不到），两个方向的判据会同时 0 命中 ⇒ cases=0 / failures=0
//   全绿（审核实测 Z5：81 行头文件 + 一行 int zz_probe_no_inline(int a) { return a; } ⇒ ALL PASS）。
//   判定刻意保守（宁可少报也不要误杀）：
//     · 只认同一行内「) + 空白 + {」，且配对 ( 前的标识符不是控制关键字
//       （if / for / while / switch / else / do / catch / constexpr）——if (x) { 是合法写法；
//       constexpr 单列进表的原因（审核实测 1 处 RED）：`if constexpr (…) {` 配对 ( 前的标识符是 constexpr
//       而不是 if ⇒ 不进表就被当成「函数式定义」误报。仓库既有两处 if constexpr（Dx11FsrBridge.cpp:2553 /
//       :3276）都是「{ 换行」写法，故此前没被误杀；误报的代价是逼人把判据改松（比漏判更糟，§三 #24 精神）。
//     · lambda 的 ]() { 形态排除（( 前是 ]）；[]{ 不构成「){」，天然不命中；
//     · 花括号在下一行的合法写法完全不进这条判据（它们由 L2-5/L2-6 管）。
//   多行签名跨行时本函数找不到配对的 ( ⇒ 放过（那是 find_function_defs 的 fail-closed 职责）。
std::vector<size_t> find_same_line_brace_defs(const std::vector<std::string> &lines)
{
    static const char *kControl[] = {"if", "else", "for", "while", "switch", "do", "catch", "constexpr"};
    std::vector<size_t> out;
    for (size_t i = 0; i < lines.size(); ++i)
    {
        const std::string &line = lines[i];
        bool hit = false;
        for (size_t p = line.find('{'); p != std::string::npos && !hit; p = line.find('{', p + 1))
        {
            size_t q = p;
            while (q > 0 && (line[q - 1] == ' ' || line[q - 1] == '\t'))
                --q;
            if (q == 0 || line[q - 1] != ')')
                continue;
            const size_t close_paren = q - 1;
            int depth = 0;
            size_t open_paren = std::string::npos;
            for (size_t k = close_paren + 1; k > 0; --k)
            {
                const char ch = line[k - 1];
                if (ch == ')')
                    ++depth;
                else if (ch == '(')
                {
                    --depth;
                    if (depth == 0)
                    {
                        open_paren = k - 1;
                        break;
                    }
                }
            }
            if (open_paren == std::string::npos)
                continue;
            size_t e = open_paren;
            while (e > 0 && (line[e - 1] == ' ' || line[e - 1] == '\t'))
                --e;
            if (e == 0 || line[e - 1] == ']')
                continue;
            size_t b = e;
            while (b > 0 && is_word_char(line[b - 1]))
                --b;
            const std::string head = line.substr(b, e - b);
            if (head.empty())
                continue;
            bool control = false;
            for (const char *w : kControl)
                control = control || (head == w);
            if (control)
                continue;
            hit = true;
        }
        if (hit)
            out.push_back(i + 1);
    }
    return out;
}

// 写一个临时探针文件（真落盘、读回、删除）。目录优先级：临时目录 → 当前工作目录。
//   为什么要回退：本机沙箱对「非工作区路径」的写入会 EACCES（实测 errno=13，%TEMP% 也拒），而 CI 上
//   %TEMP% 正常；ctest 的 cwd 是构建目录（已被 .gitignore 忽略），直接调用时是调用者所在目录。
//   两者都写不进去 ⇒ 返回 false，由调用方记红 —— 环境写不了盘不等于变异可以不跑（fail-closed）。
bool write_probe_file(const char *name, const std::string &content, std::filesystem::path &written,
                      std::string &err)
{
    std::vector<std::filesystem::path> dirs;
    std::error_code ec;
    const std::filesystem::path temp_dir = std::filesystem::temp_directory_path(ec);
    if (!ec && !temp_dir.empty())
        dirs.push_back(temp_dir);
    ec.clear();
    const std::filesystem::path cwd = std::filesystem::current_path(ec);
    if (!ec && !cwd.empty())
        dirs.push_back(cwd);
    std::string tried;
    for (const std::filesystem::path &d : dirs)
    {
        const std::filesystem::path cand = d / name;
        std::error_code ec2;
        std::filesystem::remove(cand, ec2); // 残留旧文件会让「换文件」测的是上一次的内容
        {
            std::ofstream out(cand, std::ios::binary);
            out << content;
            out.close();
            if (!out)
            {
                tried += " [" + cand.string() + "]";
                continue;
            }
        }
        written = cand;
        return true;
    }
    err = "没有任何可写目录能建探针文件：" + (tried.empty() ? std::string("(取不到临时目录)") : tried);
    return false;
}

// 把合成文本切成行（口径同 load_text：按 \n 切、文件以换行结尾时不产生额外空行）。
std::vector<std::string> split_text_lines(const char *text)
{
    std::vector<std::string> lines(1, std::string());
    for (const char *p = text; *p != '\0'; ++p)
    {
        if (*p == '\n')
            lines.push_back(std::string());
        else
            lines.back().push_back(*p);
    }
    if (!lines.empty() && lines.back().empty())
        lines.pop_back();
    return lines;
}

// 正对照：先证明检测器活着，再相信它的 0 命中（AGENTS.md §三 #24）。
void self_proof(Ctx &c)
{
    const int before = c.fails;
    int checks = 0;
    auto expect = [&](size_t got, size_t want, const char *what) {
        ++checks;
        if (got != want)
            c.bad("正对照", std::string(what) + " = " + std::to_string(got) + "（期望 " + std::to_string(want) +
                                "）：检测器本身失效 ⇒ 上面那些「0 命中」不能当证据");
    };
    // 一次塞进全部禁令词 + 一个 g_ + 一个 static 变量；合并命中数必须正好等于禁令条数。
    const std::string poison =
        "log_ngx(L\"x\"); std::string a; std::wstring b; std::atomic<int> n; GetTickCount(); qpc_us(); "
        "Sleep(1); ffx12::f(); ID3D11A p; IDXGIB q; p = new int; q = malloc(1); throw 1; g_hdr = 0; "
        "static int counter = 0;";
    size_t got = 0;
    for (const BanSpec &spec : kBans)
        got += count_ban(spec, poison);
    expect(got, kBanCount, "禁令词合并命中数");
    expect(count_globals(poison), 1, "g_hdr 命中数");
    expect(count_globals("x = cfg_hdr + msg_pool;"), 0, "反对照 cfg_hdr/msg_pool 命中数");
    expect(count_static_mutable(poison), 1, "static int 命中数");
    expect(count_static_mutable("static constexpr int k = 0; static_assert(k == 0);"), 0,
           "反对照 static constexpr / static_assert 命中数");
    expect(count_word("renewal update newline", "new"), 0, "反对照 renewal/newline 命中数");
    expect(collect_includes({"#include <d3d11.h>"}).size(), 1, "抽 #include 命中数");
    // R"( 兜底：先证明「命中即报错」这条规则真的会触发（否则它只是一句注释）。
    //   探针文件必须真落盘：读不到文件时 load_text 也会返回 false —— 那会让这条正对照因为**错的理由**
    //   通过（§三 #21/#24）。故先断言写入成功，再断言失败原因是 R"( 而不是「打不开」。
    {
        std::vector<std::string> rlines;
        std::string rjoined;
        std::string rraw;
        std::string rerr;
        std::filesystem::path tmp;
        std::string werr;
        ++checks;
        if (!write_probe_file("ngx_decisions_rawstr_probe.cpp", "const char *s = R\"(has // and /* inside)\";\n",
                              tmp, werr))
        {
            c.bad("正对照", "R\"( 探针写不落盘：" + werr);
        }
        else
        {
            const bool ok = load_text(tmp.string(), rlines, rjoined, rraw, rerr);
            expect(ok ? 0 : 1, 1, "R\"( 必须 fail-closed 报错");
            expect(rerr.find("R\"(") == std::string::npos ? 0 : 1, 1, "R\"( 报错文本必须点出 R\"(");
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
    }

    struct DefCase
    {
        const char *what;
        const char *text;
        size_t want_defs;
        size_t want_missing;
    };
    const DefCase kDefCases[] = {
        {"缺 inline", "int f(int a)\n{\n    return a;\n}", 1, 1},
        {"有 inline", "inline constexpr int f(int a)\n{\n    return a;\n}", 1, 0},
        {"if 不是函数定义", "if (a != 0)\n{\n    return 1;\n}", 0, 0},
        {"static_assert 不是函数定义", "static_assert(sizeof(int) == 4, \"x\");", 0, 0},
        {"多行签名必须报错", "int f(\n    int a)\n{\n    return a;\n}", 0, 0},
    };
    for (const DefCase &dc : kDefCases)
    {
        const std::vector<std::string> lines = split_text_lines(dc.text);
        std::vector<bool> inline_flags;
        std::string err;
        const std::vector<size_t> defs = find_function_defs(lines, inline_flags, err);
        size_t missing = 0;
        for (bool inl : inline_flags)
            missing += inl ? 0 : 1;
        const bool multiline = (std::strcmp(dc.what, "多行签名必须报错") == 0);
        if (multiline)
            expect(err.empty() ? 0 : 1, 1, "多行签名必须 fail-closed 报错");
        else
        {
            expect(defs.size(), dc.want_defs, dc.what);
            expect(missing, dc.want_missing, dc.what);
        }
    }

    // L2-7 检测器的正对照（**四例都必须真跑**）：违规必须报、合法写法与控制语句必须不报。
    //   审核实测 Z5 的反面：不写 inline 的同行 { 定义曾让 cases=0 / failures=0 全绿。
    struct BraceCase
    {
        const char *what;
        const char *text;
        size_t want;
    };
    const BraceCase kBraceCases[] = {
        {"同行写 { 的函数定义必须报", "inline int f(int a) { return a; }", 1},
        {"不写 inline 的同行 { 定义也必须报", "int zz_probe_no_inline(int a) { return a; }", 1},
        {"左大括号独立成行的合法定义不报", "inline int g(int a)\n{\n    return a;\n}", 0},
        {"if 控制语句不报", "if (x) { y(); }", 0},
        {"for 控制语句不报", "for (int i = 0; i < 3; ++i) { y(); }", 0},
        {"if constexpr 控制语句不报", "if constexpr (sizeof(int) == 4) { y(); }", 0},
        {"lambda 不报", "auto f = []() { return 1; };", 0},
    };
    for (const BraceCase &bc : kBraceCases)
        expect(find_same_line_brace_defs(split_text_lines(bc.text)).size(), bc.want, bc.what);
    // 回归对照单独打印（上表的断言只在失败时出文字，通过时只有汇总数）：把「合法控制写法不报 / 真违规
    //   仍报」两侧结果直接留在输出里，人不必读测试源码就能核。这里只重算、不改判据。
    std::printf("  L2-7 回归对照：if constexpr (…) { … } 命中 %zu（期望 0）/ 同行 { 的函数定义命中 %zu（期望 1）\n",
                find_same_line_brace_defs(split_text_lines("if constexpr (sizeof(int) == 4) { y(); }")).size(),
                find_same_line_brace_defs(split_text_lines("inline int f(int a) { return a; }")).size());
    // 落盘副本版（与 R"( 探针同口径）：合成文本走的虽是同一个函数，但只有真写盘、真读回才能排除「行尾 /
    //   编码让盘上内容与合成文本不同」这一类差异。文件里同时放一条 if constexpr 与一条同行 { 定义 ⇒
    //   期望恰好 1 处命中（后者）。写不进盘 ⇒ 记红：环境写不了盘不等于变异可以不跑（fail-closed）。
    {
        std::filesystem::path tmp;
        std::string werr;
        const char *kProbe = "inline int probe_ok(int a)\n{\n    return a;\n}\n"
                             "if constexpr (sizeof(int) == 4) { y(); }\n"
                             "inline int probe_bad(int a) { return a; }\n";
        if (!write_probe_file("ngx_decisions_if_constexpr_probe.cpp", kProbe, tmp, werr))
            c.bad("正对照", "if constexpr 探针写不落盘：" + werr);
        else
        {
            std::vector<std::string> plines;
            std::string pjoined;
            std::string praw;
            std::string perr;
            ++checks;
            if (!load_text(tmp.string(), plines, pjoined, praw, perr))
                c.bad("正对照", "if constexpr 探针读不回来：" + perr);
            else
                expect(find_same_line_brace_defs(plines).size(), 1, "落盘副本：if constexpr 不报、同行 { 定义仍报");
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
    }

    std::printf("  正对照 %d 项，失败 %d 项（检测器在真命中时会报，「0 命中」才可能是证据）\n", checks,
                c.fails - before);
}

// L2-6 纯层函数清单：后续批次逐条登记 函数名 / 出处（符号 + 基线行号；行号会腐烂，故必须带符号）/
//   例数 / 判据 ID。空表不是空转：谁在头里加了函数却没登记，下面的「定义数 == 清单条数」立刻红；
//   同行写 { 的定义由 L2-7 直接报红（不依赖是否写了 inline、也不依赖是否登记）。
struct FuncEntry
{
    const char *func;
    const char *site;
    int cases;
    const char *criteria;
};

const std::vector<FuncEntry> kFuncList = {
    {"hdr_value", "resolve_is_hdr @ a8274c8:2909-2964（判定段）", 3, "F1 / E-1"},
    {"hdr_source_name", "resolve_is_hdr @ a8274c8:2944-2954 / :2960（取证段）", 4, "F1 / E-1"},
    {"flags_input_bits", "flags_input_bits :2986-2997 + build_create_flags :3068-3070", 8, "F1 / E-1"},
    // A-4：120 格是**复合决策**的笛卡尔积（5 rc × 2 × 2 × 6），每格同时执行两个函数 ⇒
    //   例数按「主判据归属」拆：白名单 rc 自己只有 5 个格（§C-3.4「矩阵就是 5 个 rc 各一格」），
    //   余下 115 格归 key/间隔闸门。5 + 115 = 120，与矩阵实际执行数吻合（run() 总账再核）。
    {"is_retry_eligible_rc", "create_feature 白名单 rc @ a8274c8:4247-4248（retry_eligible）", 5,
     "F1 / E-1"},
    {"should_retry_create", "dispatch 第 5 步后 key/间隔闸门 @ 4c30041+5b:6615-6620", 115, "F1 / E-1"},
    // A-5：例数 = 22（计划 §C-3.5 的 strength-2 覆盖表，钉死不重贪心）+ 6（定向）。
    //   ★ 22 行到不了 CrossReuse / CrossReuseSkipResources 两个出口（见 check_reuse_domain_pin 的
    //   320 格穷举），定向 6 例不是凑数而是那两个出口的唯一证人。
    {"instance_reuse", "ensure_instance @ f880665:4713-4751（四条复用判据；动作全部留在壳）", 30,
     "F1 / E-1"},
    // A-6：40 例 = 配置闸门 16（zc_gate_config）+ 指针闸门 8（zc_gate_pointers）+ 方向 8 × 2 个调用点（zc_decide_dir）。
    //   ★ 方向段的第二组 8 例是同一 3-bool 域的重放（调用点接线），**不增加纯层决策覆盖** ——
    //   计划 §C-3.6 的 R-T 段：不得说成「40 个不同的纯层决策组合」，正确口径是
    //   「纯层 24 格 + 调用点接线 16 格」。
    {"zc_gate_config", "zc_evaluate 配置闸门 @ 1f3c563:3879-3898（①–④；无占位 false）", 16, "F1 / E-1"},
    {"zc_gate_pointers", "zc_evaluate 指针闸门 @ 1f3c563:3901-3915（⑤–⑥；无解引用、无 D3D）", 8, "F1 / E-1"},
    {"zc_decide_dir", "zc_evaluate 两方向判定 @ 1f3c563:3916-3950（⑦–⑬；D3D 求值留壳）", 16, "F1 / E-1"},
};

// L2-6 的 inline 计数口径（A-4 起）= 函数清单条数 + 已登记的 inline 常量条数。
//   为什么需要单列：A-4 把 kFeatureCreateRetryMinMs 搬进纯层，它**必须**写 inline（header-only ⇒
//   多个 TU 只有一份定义，⑦ 条同源）；而 L2-6 原来的判据假设「inline 只属于函数」⇒ 不登记就
//   会把「加了一个常量」读成「漏登记一个函数」。登记表两头都钉：每条的声明文本必须恰好命中 1 次
//   （inline / 类型 / 初值任何一处漂移都红），且 inline 总数仍须 == 函数清单 + 常量清单（不是 >=）。
//   2026-12-06（D-9）：A-4 新增第二个 inline 常量 kRetryEligibleRc，同批登记 —— 不登记就会被读成
//   「漏登记一个函数」（inline 总数对不上），六道门自己先红。
struct InlineConstEntry
{
    const char *name;
    const char *decl;
};
const std::vector<InlineConstEntry> kInlineConsts = {
    {"kFeatureCreateRetryMinMs", "inline constexpr std::uint64_t kFeatureCreateRetryMinMs = 2000;"},
    {"kRetryEligibleRc", "inline constexpr std::uint32_t kRetryEligibleRc = 0xBAD00010u;"},
};

bool load_header(const std::string &dir, std::vector<std::string> &lines, std::string &joined,
                 std::string &raw_joined, Ctx &c)
{
    std::string err;
    if (!load_text(dir + "/" + kHeaderRel, lines, joined, raw_joined, err))
    {
        // 只有「打不开」才提示查目录；把目录提示挂到 R"( / 注释未闭合上会把人往错误方向带。
        const bool not_found = err.rfind("无法打开", 0) == 0;
        c.bad("L2-load", err + (not_found ? "（源码目录实参对不对？本测试只接受显式传入的目录）" : ""));
        return false;
    }
    if (lines.empty())
    {
        c.bad("L2-load", std::string(kHeaderRel) + " 为空（0 行），拒绝继续扫描（fail-closed）");
        return false;
    }
    size_t non_blank = 0;
    for (const std::string &s : lines)
        non_blank += trim_copy(s).empty() ? 0 : 1;
    if (non_blank == 0)
    {
        c.bad("L2-load", std::string(kHeaderRel) + " 剥注释后没有任何非空行（fail-closed）");
        return false;
    }
    bool ok = true;
    size_t positions[kAnchorCount] {};
    for (size_t i = 0; i < kAnchorCount; ++i)
    {
        const size_t hits = count_sub(raw_joined, kHeaderAnchors[i].needle);
        std::printf("  %s 结构锚实测 %zu 次（期望恰好 1 次）: %s\n", kHeaderAnchors[i].id, hits,
                    kHeaderAnchors[i].needle);
        if (hits != 1)
        {
            c.bad(kHeaderAnchors[i].id, "结构锚命中 " + std::to_string(hits) + " 次（期望恰好 1 次）：" +
                                            kHeaderAnchors[i].needle +
                                            " —— 文件被截断、删改或内容不符");
            ok = false;
        }
        else
        {
            positions[i] = raw_joined.find(kHeaderAnchors[i].needle);
        }
    }
    if (!ok)
        return false;
    if (positions[0] >= positions[1])
    {
        c.bad("L2-load", "结构锚相对顺序倒置（L2-load-a 必须在 L2-load-b 之前）");
        return false;
    }
    const size_t raw_total = raw_line_count(raw_joined);
    const size_t tail_line = line_number_at(raw_joined, positions[1]);
    if (raw_total < tail_line || (raw_total - tail_line) > kTailMaxDistanceFromEof)
    {
        const size_t dist = (raw_total >= tail_line) ? (raw_total - tail_line) : 0;
        c.bad("L2-load-b", "尾锚距文件末尾 " + std::to_string(dist) + " 行，超过上限 " +
                               std::to_string(kTailMaxDistanceFromEof) + " 行（共 " +
                               std::to_string(raw_total) + " 行，尾锚在第 " + std::to_string(tail_line) +
                               " 行）");
        return false;
    }
    return true;
}

void scan_l2(const std::vector<std::string> &lines, const std::string &joined, Ctx &c)
{
    const std::vector<IncludeRef> incs = collect_includes(lines);
    std::string detail;
    for (const IncludeRef &r : incs)
        detail += r.token + " ";
    std::printf("  L2-1 include 实测 %zu 条（白名单 %zu / 期望 %zu）: %s\n", incs.size(), kWhitelistCount,
                kExpectedCount, detail.c_str());
    if (incs.empty())
        c.bad("L2-1", "#include 实测 0 条：纯层至少要 include <cstdint>，0 条意味着抽取判据本身失效");
    for (const IncludeRef &r : incs)
    {
        const std::string site = "第 " + std::to_string(r.line) + " 行的 " + r.token;
        if (!in_list(kIncludeWhitelist, kWhitelistCount, r.token))
            c.bad("L2-1", site + " 不在纯枚举/常量头白名单内（接口型头会把宿主测试抵押给实机）");
        else if (!in_list(kIncludeExpected, kExpectedCount, r.token))
            c.bad("L2-1", site + " 不在本批期望集合内：引入新头必须同批改期望集合与白名单");
    }
    for (size_t i = 0; i < kExpectedCount; ++i)
    {
        size_t hits = 0;
        for (const IncludeRef &r : incs)
            hits += (r.token == kIncludeExpected[i]) ? 1 : 0;
        if (hits != 1)
            c.bad("L2-1", std::string("期望的 ") + kIncludeExpected[i] + " 应恰好出现 1 次，实测 " +
                              std::to_string(hits) + " 次");
    }

    detail.clear();
    for (const BanSpec &spec : kBans)
    {
        const size_t hits = count_ban(spec, joined);
        detail += std::string(spec.needle) + "=" + std::to_string(hits) + " ";
        if (hits != 0)
            c.bad(spec.id, std::string("命中 ") + std::to_string(hits) + " 处：" + spec.needle);
    }
    std::printf("  L2-2 禁令 %zu 项（期望全 0）: %s\n", kBanCount, detail.c_str());
    const size_t globals = count_globals(joined);
    const size_t statics = count_static_mutable(joined);
    std::printf("  L2-3 g_[a-z] 命中=%zu（期望 0）；L2-4 static 可变状态 命中=%zu（期望 0）\n", globals, statics);
    if (globals != 0)
        c.bad("L2-3", "命中 " + std::to_string(globals) + " 处 g_[a-z]：纯层不许读全局，事实必须由入参传进来");
    if (statics != 0)
        c.bad("L2-4", "命中 " + std::to_string(statics) + " 处 static 非 const 状态：纯层不许有跨调用记忆");

    std::vector<bool> inline_flags;
    std::string err;
    const std::vector<size_t> defs = find_function_defs(lines, inline_flags, err);
    if (!err.empty())
        c.bad("L2-5", err);
    std::printf("  L2-5 函数定义实测 %zu 个（本批期望 %zu；每个都必须显式 inline）\n", defs.size(),
                kFuncList.size());
    for (size_t i = 0; i < defs.size(); ++i)
    {
        std::printf("    第 %zu 行 %s\n", defs[i], inline_flags[i] ? "[OK] inline" : "[缺 inline]");
        if (!inline_flags[i])
            c.bad("L2-5", "第 " + std::to_string(defs[i]) +
                              " 行的函数定义没写 inline：header-only 不写 inline ⇒ 每个包含它的 TU 各定义一份");
    }

    // L2-7：同行写 { 的函数定义（与是否 inline / 是否登记无关）—— 专堵 find_function_defs 看不见的那种形态。
    const std::vector<size_t> same_line = find_same_line_brace_defs(lines);
    std::printf("  L2-7 同行写 { 的函数定义实测 %zu 处（期望 0；控制语句 / lambda 不计）\n", same_line.size());
    for (const size_t line_no : same_line)
        c.bad("L2-7", "第 " + std::to_string(line_no) + " 行左大括号未独立成行（AGENTS.md §二.1）");
}

void scan_func_list(const std::vector<std::string> &lines, const std::string &joined, Ctx &c)
{
    c.note("  --- L2-6 纯层函数清单（例数计入 cases）---");
    std::vector<bool> inline_flags;
    std::string err;
    const std::vector<size_t> defs = find_function_defs(lines, inline_flags, err);
    const size_t ledgers = kFuncList.size();
    // 同行写 { 的定义 find_function_defs 认不出（它只认「) 结尾 + 下一行 {」）。这里同时拿 L2-7 的命中数，
    //   只用于把「定义数 / inline 数对不上」的失败信息**指向真正的原因**（同行写 { 违反 §二.1）：
    //   该写法即使登记了也会红（defs=0 != ledger=1），保留红是设计行为，但不能让人对着「没登记」去查。
    const std::vector<size_t> same_line_defs = find_same_line_brace_defs(lines);
    const size_t same_line = same_line_defs.size();
    std::string same_line_hint;
    if (same_line > 0)
        same_line_hint = "；另有 " + std::to_string(same_line) +
                         " 处「同行写 { 的函数定义」不被支持：请左大括号独立成行（AGENTS.md §二.1）"
                         "—— 同行写 { 时本检测器看不见它，即使登记了也会因定义数对不上而红";
    // inline 常量登记表：声明文本逐条恰好命中 1 次；命中数加进 inline 期望值。
    size_t inline_consts = 0;
    for (const InlineConstEntry &ic : kInlineConsts)
    {
        const size_t hits = count_sub(joined, ic.decl);
        if (hits != 1)
            c.bad("L2-6", std::string("inline 常量 ") + ic.name + " 的声明文本应恰好命中 1 次，实测 " +
                              std::to_string(hits) + " 次（inline/类型/初值被改过，或登记过期）");
        else
            ++inline_consts;
    }
    const size_t inlines = count_word(joined, "inline");
    const size_t inline_expected = ledgers + kInlineConsts.size();
    std::printf("  L2-6 函数定义实测 %zu 个 / inline 关键字 %zu 次 / 函数清单 %zu + inline 常量 %zu = %zu"
                "（三者必须相等）\n",
                defs.size(), inlines, ledgers, inline_consts, inline_expected);
    for (size_t i = 0; i < defs.size(); ++i)
    {
        std::printf("    第 %zu 行 %s\n", defs[i], inline_flags[i] ? "[OK] inline" : "[缺 inline]");
        if (!inline_flags[i])
            c.bad("L2-6", "第 " + std::to_string(defs[i]) +
                              " 行的函数定义没写 inline：header-only 不写 inline ⇒ 每个包含它的 TU 各定义一份");
    }
    if (inlines != inline_expected)
        c.bad("L2-6", "inline 出现次数（" + std::to_string(inlines) + "）!= 函数清单 + inline 常量（" +
                           std::to_string(inline_expected) +
                           "）：有函数定义没登记进清单，或有未登记的 inline 变量（同行写 { 的形态"
                           " find_function_defs 看不见，只能靠这条兜）" +
                           same_line_hint);
    std::printf("  %-20s %-40s %6s %s\n", "函数名", "出处（符号 @ 基线行号）", "例数", "判据 ID");
    if (ledgers == 0)
        std::printf("  （空表：无决策函数；后续批次逐条登记）\n");
    for (size_t i = 0; i < ledgers; ++i)
    {
        const FuncEntry &entry = kFuncList[i];
        std::printf("  %-20s %-40s %6d %s\n", entry.func, entry.site, entry.cases, entry.criteria);
        if (count_sub(joined, entry.func) == 0)
            c.bad("L2-6", std::string("清单登记的 ") + entry.func + " 在 NgxDecisions.h 里查不到（清单与实现脱节）");
        if (entry.cases <= 0)
            c.bad("L2-6", std::string("清单登记的 ") + entry.func + " 例数必须 > 0（空举例 == 空转的矩阵）");
    }
    if (err.empty() && defs.size() != ledgers)
        c.bad("L2-6", "头文件里的函数定义数（" + std::to_string(defs.size()) + "）!= 清单条目数（" +
                           std::to_string(ledgers) + "）：新增决策函数必须在本表登记一行" + same_line_hint);
}

// ===========================================================================
// A-1 双跑夹具：oracle（两态契约的逐行转录）+ 7 格矩阵
// ===========================================================================
// oracle 出处：阶段 4 批次 1 的契约（NgxHdr 两态 {0,1}）。转录纪律：
//   · 判据只有两问：① hdr_mode == 1 吗；② 来源串是哪个（三选一）。
//   · 三串 `forced-on` / `forced-off` / `invalid-fallback` 是**日志契约**，逐字节照抄。
//   · 无效值（auto / 空 / 无法识别）在解析层已映射成 0，所以 invalid 只影响**来源串**、
//     不影响决策值 —— 这正是 (0,true) 与 (0,false) 都是 SDR 的原因。
struct OracleOut
{
    bool hdr = false;
    const char *src = "";
};

OracleOut oracle_resolve_is_hdr(int hdr_mode, bool invalid)
{
    OracleOut out;
    out.hdr = (hdr_mode == 1);
    if (out.hdr)
        out.src = "forced-on";
    else
        out.src = invalid ? "invalid-fallback" : "forced-off";
    return out;
}

using HdrValueFn = bool (*)(int);
using HdrSourceFn = const char *(*)(int, bool);

const char *bool_text(bool v)
{
    return v ? "true" : "false";
}

// 7 格：3 决策（hdr_mode = 0/1/2）+ 4 取证（hdr_mode {0,1} × invalid {false,true}）。
//   hdr_mode=2 是**防御性输入**（解析层只可能产出 0/1），单列一格钉住「非 1 即 SDR」。
//   任一处不等 ⇒ 一条带 field / expected / actual / input 四要素的失败行（计划 §C-4 E-1 段）。
int compare_hdr_matrix(HdrValueFn value_fn, HdrSourceFn source_fn, bool dump,
                       std::vector<std::string> &fails)
{
    int cases = 0;
    const int hdr_modes[] = {0, 1, 2};

    for (const int hdr_mode : hdr_modes)
    {
        ++cases;
        const OracleOut oracle = oracle_resolve_is_hdr(hdr_mode, false);
        const bool actual = value_fn(hdr_mode);
        if (actual != oracle.hdr)
        {
            fails.push_back("cand=A-1 field=hdr expected=" + std::string(bool_text(oracle.hdr)) +
                            " actual=" + std::string(bool_text(actual)) + " input={hdr_mode=" +
                            std::to_string(hdr_mode) + "}");
        }
        else if (dump)
        {
            std::printf("    [A-1 hdr] hdr_mode=%d => hdr=%s\n", hdr_mode, bool_text(actual));
        }
    }

    const int src_modes[] = {0, 1};
    for (const int hdr_mode : src_modes)
    {
        for (int invalid = 0; invalid <= 1; ++invalid)
        {
            ++cases;
            const OracleOut oracle = oracle_resolve_is_hdr(hdr_mode, invalid != 0);
            const char *actual = source_fn(hdr_mode, invalid != 0);
            if (std::strcmp(actual, oracle.src) != 0)
            {
                fails.push_back(std::string("cand=A-1 field=src expected=\"") + oracle.src + "\" actual=\"" +
                                actual + "\" input={hdr_mode=" + std::to_string(hdr_mode) +
                                ", invalid=" + bool_text(invalid != 0) + "}");
            }
            else if (dump)
            {
                std::printf("    [A-1 src] hdr_mode=%d invalid=%s => \"%s\"\n", hdr_mode,
                            bool_text(invalid != 0), actual);
            }
        }
    }
    return cases;
}

int run_hdr_matrix(bool dump, Ctx &c)
{
    c.note("--- A-1 决策用例矩阵（oracle 转录自两态契约）---");
    std::vector<std::string> fails;
    const int executed =
        compare_hdr_matrix(ngx_decide::hdr_value, ngx_decide::hdr_source_name, dump, fails);
    for (const std::string &one : fails)
        c.bad_line(one);
    std::printf("  A-1 矩阵执行 %d 例，失败 %zu 例（3 决策 = hdr_mode 0/1/2；"
                "4 取证 = hdr_mode {0,1} × invalid {false,true}）\n",
                executed, fails.size());

    return executed;
}

// ===========================================================================
// A-3 双跑夹具：位图 oracle（旧逻辑逐行转录）+ 8 格矩阵
// ===========================================================================
// oracle 出处：a8274c8:Dx11FsrBridge/NgxBackend.cpp:2986-2997（flags_input_bits 的三条 if |=）与
//   :3068-3070（build_create_flags 里**逐行同形**的同一段）。搬家前这段映射写了两遍、位定义却共用
//   同一套常量；本批之后两处共用 ngx_decide::flags_input_bits，oracle 就是「以常量按旧 if 链拼出期
//   望值」的那份旧写法。
//   ⚠ 本 oracle 没有 A-1 那种 11 个字面量可做文本自钉，故**不设**独立的文本自钉。真正兜住 oracle 结构
//   （三个 if 各对一位、顺序与旧代码一致）的是矩阵里的 **bits_literal 支**：它用 1u/2u/4u 按格拼字面量，
//   两位互换时该支必然红（depth≠mv 的 4 格，期望值按位置写死）。实测变异 A-3-M1（depth 的位写成
//   1u<<0）：失败=8 = 4 格（depth=true）× 2 支，bits 与 bits_literal 各 4 条。
//   **不是** L2-6，**也不是** A-3-pin —— L2-6 只校验「定义数 == inline 数 == 清单条数」，与 oracle 结构
//   无关；A-3-pin 只钉三个常量的位值与 0x0 / 0x7 两个边界，**不覆盖两位互换**（6 项在互换两位时全绿）。
using FlagsFn = unsigned (*)(bool, bool, bool);

std::string bits_text(unsigned v)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%X", v);
    return buf;
}

// 8 格 = {is_hdr, depth_inverted, mv_jittered} 全组合（计划 §C-3.3）。
// ★ 每格比**两个**期望值，这是本判据不恒为真的关键：
//   ① oracle：用 kFlagsInput* 常量按旧 if 链拼 —— 抓「三个 if 的位选错 / 顺序错」；
//   ② 字面量：用 1u / 2u / 4u 按格拼 —— 抓「位常量本身写错」（例如三条都写 1u<<0）。
//      只做 ① 时，常量被整体改错 ⇒ oracle 与实现一起错 ⇒ 8 格全绿（AGENTS.md §三 #21 的形态）。
//   ② 天然含两个边界：全 false ⇒ 0x0、全 true ⇒ 0x7（A-3-pin 还会单独再断言一次）。
int compare_flags_matrix(FlagsFn fn, bool dump, std::vector<std::string> &fails)
{
    int cases = 0;
    for (int is_hdr = 0; is_hdr <= 1; ++is_hdr)
    {
        for (int depth_inverted = 0; depth_inverted <= 1; ++depth_inverted)
        {
            for (int mv_jittered = 0; mv_jittered <= 1; ++mv_jittered)
            {
                ++cases;
                const bool h = is_hdr != 0;
                const bool d = depth_inverted != 0;
                const bool mv = mv_jittered != 0;
                unsigned oracle = 0;
                if (h)
                    oracle |= ngx_decide::kFlagsInputIsHdr;
                if (d)
                    oracle |= ngx_decide::kFlagsInputDepthInvert;
                if (mv)
                    oracle |= ngx_decide::kFlagsInputMvJittered;
                const unsigned literal = (h ? 1u : 0u) | (d ? 2u : 0u) | (mv ? 4u : 0u);
                const unsigned actual = fn(h, d, mv);
                const std::string input = "input={is_hdr=" + std::string(bool_text(h)) +
                                          ", depth_inverted=" + bool_text(d) + ", mv_jittered=" +
                                          bool_text(mv) + "}";
                if (actual != oracle)
                    fails.push_back("cand=A-3 field=bits expected=" + bits_text(oracle) +
                                    " actual=" + bits_text(actual) + " " + input);
                if (actual != literal)
                    fails.push_back("cand=A-3 field=bits_literal expected=" + bits_text(literal) +
                                    " actual=" + bits_text(actual) + " " + input);
                else if (dump)
                    std::printf("    [A-3 bits] is_hdr=%s depth_inverted=%s mv_jittered=%s => %s\n",
                                bool_text(h), bool_text(d), bool_text(mv), bits_text(actual).c_str());
            }
        }
    }
    return cases;
}

int run_flags_matrix(bool dump, Ctx &c)
{
    c.note("--- A-3 位图矩阵（oracle 逐行转录自 a8274c8:2986-2997 / :3068-3070）---");
    std::vector<std::string> fails;
    const int executed = compare_flags_matrix(ngx_decide::flags_input_bits, dump, fails);
    for (const std::string &one : fails)
        c.bad_line(one);
    std::printf("  A-3 矩阵执行 %d 例，失败 %zu 例（8 = 2 is_hdr × 2 depth_inverted × 2 mv_jittered）\n",
                executed, fails.size());

    // A-3-pin：位常量与两个边界支的定点断言（不经过矩阵的 expected 计算）。
    // ★ 为什么必须有：矩阵的 oracle 支用的是同一批常量，常量写错时它跟着错；这里用字面量
    //   1/2/4/0/7 再钉一遍，把「1u<<0/1/2 写错还全绿」这条路堵死（lead 点名的边界值 0 与 7）。
    struct Pin
    {
        const char *what;
        unsigned actual;
        unsigned expected;
    };
    const Pin pins[] = {
        {"kFlagsInputIsHdr == 1u<<0", ngx_decide::kFlagsInputIsHdr, 1u},
        {"kFlagsInputDepthInvert == 1u<<1", ngx_decide::kFlagsInputDepthInvert, 2u},
        {"kFlagsInputMvJittered == 1u<<2", ngx_decide::kFlagsInputMvJittered, 4u},
        {"三位常量按位或 == 0x7",
         ngx_decide::kFlagsInputIsHdr | ngx_decide::kFlagsInputDepthInvert | ngx_decide::kFlagsInputMvJittered,
         7u},
        {"全 false 的位值 == 0x0（边界）", ngx_decide::flags_input_bits(false, false, false), 0u},
        {"全 true 的位值 == 0x7（边界）", ngx_decide::flags_input_bits(true, true, true), 7u},
    };
    int pin_bad = 0;
    for (const Pin &pin : pins)
    {
        if (pin.actual != pin.expected)
        {
            ++pin_bad;
            c.bad("A-3-pin", std::string("实测 ") + bits_text(pin.actual) + " / 期望 " +
                                 bits_text(pin.expected) + "：" + pin.what);
        }
    }
    if (pin_bad == 0)
        std::printf("  A-3-pin：6 项位常量/边界定点断言与基线一致（含 0x0 与 0x7 两个边界）\n");
    return executed;
}

// ===========================================================================
// A-4 双跑夹具：oracle（旧逻辑逐行转录）+ 120 格矩阵 + A-4-pin
// ===========================================================================
// oracle 出处：a8274c8:Dx11FsrBridge/NgxBackend.cpp:4248（白名单 rc）与 :6356-6361（key/间隔闸门）。
// 转录纪律：逐表达式对应，不改写、不合并、不「顺手写得更清楚」。
std::string u64_hex_text(std::uint64_t v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(v));
    return buf;
}

std::string u64_dec_text(std::uint64_t v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%llu", static_cast<unsigned long long>(v));
    return buf;
}

// ★ 阈值写**字面量 2000**，不引 ngx_decide::kFeatureCreateRetryMinMs：oracle 引常量时「常量与实现
//   一起改错」会让 120 格全绿（A-1-pin / A-3 字面量支同一个失效模式）。字面量让「阈值被改成 3000」
//   在 (T+2000) 那格直接红；A-4-pin 再直接断言常量本身 == 2000。
bool oracle_is_retry_eligible_rc(unsigned rc)
{
    return rc == 0xBAD00010u;
}

bool oracle_should_retry_create(bool key_valid, bool key_equal, std::uint64_t now_ms,
                                std::uint64_t fail_tick)
{
    const bool key_changed = key_valid && !key_equal;
    const bool interval_ok = key_valid && (now_ms - fail_tick) >= 2000ull;
    return key_changed && interval_ok;
}

using RetryEligibleFn = bool (*)(unsigned);
using ShouldRetryFn = bool (*)(bool, bool, std::uint64_t, std::uint64_t);

// 120 格 = 5 rc × 2 key_valid × 2 key_equal × 6 组时间戳（计划 §C-3.4）。
// ★ rc 的次序把白名单放第一：这样 §C-6 M-3（`>=`→`>`）的第一条红行落在 (0xBAD00010, key_valid=true,
//   key_equal=false, T+2000) 上，与计划对 M-3 的描述「field=retry + elapsed=2000 那格」一致。
// ★ 每格断言**三件**事（不是一件）：① is_retry_eligible_rc(rc) 自身；② should_retry_create 自身；
//   ③ 复合判定 eligible && should。只断言复合会放过「两个函数各错一半、复合值恰好相同」的实现；
//   只断言两个函数则与「壳是否真的把两者 AND 起来」脱钩。三条都要有。
// ★ 覆盖分解（计划 §C-3.7：逐格回答「生产路径上真会被构造出来吗」，答不上来的不计入覆盖）。
//   120 个**枚举格**按「可达性」分三类，**三类互斥、并集 = 120**：
//   | 类别                  | 格数 | 组成                                                        |
//   |-----------------------|------|-------------------------------------------------------------|
//   | 活覆盖                | 32   | rc≠0（4）× key_valid=true × key_equal{0,1}（2）× 前四组时间戳（4）|
//   | 防御性（不可达）      | 56   | rc=0 的 24 格 ∪ 后两组回绕时间戳的 40 格，交 8 格 ⇒ 24+40−8   |
//   | 可达但该维被短路钉死  | 32   | key_valid=false ∧ rc≠0 ∧ 前四组时间戳 ⇒ 4×1×2×4              |
//   | 合计                  | 120  | 32 + 56 + 32                                                |
//   · 「防御性（不可达）」的根据：① rc=0 是 Success，而 `is_retry_eligible_rc` 只在 create_feature 的
//     **失败分支**被调用，生产路径上 rr 不可能是 Success；② 末两组时间戳（(0,0xFFFFFFFF) /
//     (0xFFFFFFFF,0)）在 key_valid=true 时需要 now_ms < fail_tick（GetTickCount64 单调、fail_tick 由
//     同一次失败记录写入 ⇒ 不成立），在 key_valid=false 时需要 fail_tick≠0（该状态下从不写 fail_tick），
//     两头都构造不出来。
//   · 「可达但该维被短路钉死」**不是**防御性输入，别混成一类：`feature_create_failed==true` 且
//     `feature_fail_key_valid==false` 是**真实可达的生产状态**（非白名单 rc 失败时正停在这里 ——
//     NgxBackend.cpp 的 create_feature 失败分支明写「feature_fail_key_valid 保持 false ⇒ dispatch
//     的 key_changed 恒假 ⇒ 不重试」）。它不增加信息，是因为**该维被壳侧短路钉死**：key_equal 恒
//     false、now_ms 恒 0、fail_tick 恒 0（从未写、或已被清锁重试清零）⇒ 32 格里真实输入只有 4 个
//     （每个 rc 一个）。⇒「可达但不可独立变化」与「不可达」是两件事。
//   不得写成「120 格活覆盖」或「120 个互不相同的决策」—— 枚举域大小 ≠ 活覆盖（§C-3.7 的规则，
//   同族错误已出现三次）。
int compare_retry_matrix(RetryEligibleFn eligible_fn, ShouldRetryFn retry_fn, bool dump,
                         std::vector<std::string> &fails)
{
    int cases = 0;
    const unsigned rcs[] = {0xBAD00010u, 0u, 0xBAD0000Bu, 0xBAD00001u, 0xFFFFFFFFu};
    const std::uint64_t t = 1000000ull;
    struct Times
    {
        std::uint64_t now_ms;
        std::uint64_t fail_tick;
        const char *label;
    };
    const Times times[] = {
        {t, t, "T,T"},
        {t + 1999ull, t, "T+1999,T"},
        {t + 2000ull, t, "T+2000,T"},
        {t + 2001ull, t, "T+2001,T"},
        {0ull, 0xFFFFFFFFull, "0,0xFFFFFFFF"},
        {0xFFFFFFFFull, 0ull, "0xFFFFFFFF,0"},
    };
    for (const unsigned rc : rcs)
    {
        for (int key_valid = 0; key_valid <= 1; ++key_valid)
        {
            for (int key_equal = 0; key_equal <= 1; ++key_equal)
            {
                for (const Times &tm : times)
                {
                    ++cases;
                    const bool kv = key_valid != 0;
                    const bool ke = key_equal != 0;
                    const bool oracle_eligible = oracle_is_retry_eligible_rc(rc);
                    const bool oracle_retry =
                        oracle_should_retry_create(kv, ke, tm.now_ms, tm.fail_tick);
                    const bool oracle_composite = oracle_eligible && oracle_retry;
                    const bool eligible = eligible_fn(rc);
                    const bool retry = retry_fn(kv, ke, tm.now_ms, tm.fail_tick);
                    const bool composite = eligible && retry;
                    const std::string input =
                        "input={rc=" + u64_hex_text(rc) + ", key_valid=" + bool_text(kv) +
                        ", key_equal=" + bool_text(ke) + ", now_ms=" + u64_hex_text(tm.now_ms) +
                        ", fail_tick=" + u64_hex_text(tm.fail_tick) +
                        ", elapsed=" + u64_dec_text(tm.now_ms - tm.fail_tick) + "}";
                    // 复合值**先**比：`>=`→`>` 这类变异的第一条红行因此是 field=retry（§C-6 M-3 的期望）。
                    if (composite != oracle_composite)
                        fails.push_back(std::string("cand=A-4 field=retry expected=") +
                                        bool_text(oracle_composite) + " actual=" +
                                        bool_text(composite) + " " + input);
                    if (eligible != oracle_eligible)
                        fails.push_back(std::string("cand=A-4 field=rc_eligible expected=") +
                                        bool_text(oracle_eligible) + " actual=" +
                                        bool_text(eligible) + " " + input);
                    if (retry != oracle_retry)
                        fails.push_back(std::string("cand=A-4 field=should_retry expected=") +
                                        bool_text(oracle_retry) + " actual=" + bool_text(retry) + " " +
                                        input);
                    if (dump)
                        std::printf("    [A-4 retry] rc=%s key_valid=%s key_equal=%s elapsed=%s => "
                                    "eligible=%s retry=%s composite=%s\n",
                                    u64_hex_text(rc).c_str(), bool_text(kv), bool_text(ke),
                                    u64_dec_text(tm.now_ms - tm.fail_tick).c_str(),
                                    bool_text(eligible), bool_text(retry), bool_text(composite));
                }
            }
        }
    }
    return cases;
}

int run_retry_matrix(bool dump, Ctx &c)
{
    c.note("--- A-4 重试判据矩阵（枚举域 120 = 5 rc × 2 key_valid × 2 key_equal × 6 组时间戳）---");
    if (dump)
        std::printf("    [A-4] 以下 120 格是枚举域，不是活覆盖，三段互斥分解："
                    "活覆盖 32（rc≠0 × key_valid=true × key_equal{0,1} × 前四组时间戳）"
                    " + 防御性不可达 56（rc=0 的 24 格 ∪ 后两组回绕时间戳的 40 格，交 8 格）"
                    " + 可达但该维被短路钉死 32（key_valid=false ∧ rc≠0 ∧ 前四组时间戳，真实输入只有 4 个）"
                    " = 120（计划 §C-3.7）。\n");
    std::vector<std::string> fails;
    const int executed = compare_retry_matrix(ngx_decide::is_retry_eligible_rc,
                                              ngx_decide::should_retry_create, dump, fails);
    for (const std::string &one : fails)
        c.bad_line(one);
    std::printf("  A-4 矩阵执行 %d 例，失败 %zu 例（5 rc × 2 key_valid × 2 key_equal × 6 时间戳；"
                "枚举域 120 = 活覆盖 32 + 防御性不可达 56 + 可达但被短路钉死 32）\n",
                executed, fails.size());

    // A-4-pin：阈值 + 三个边界支的定点断言（不经过矩阵的 expected 计算）。
    // ★ 为什么必须有：矩阵 oracle 用字面量 2000，能抓「实现侧的常量被改错」；但若有人把 oracle 的
    //   字面量与常量**一起**改，矩阵仍可能全绿 —— 这条 pin 直接读常量本身与字面量 2000 比，是
    //   「不动 oracle 也能证明阈值是 2000」的断言之一（另一处是 L2-6 的 kInlineConsts 声明文本比对；
    //   A-1-pin 同一理由）。
    // ★ 三个边界：T+1999 ⇒ false、T+2000 ⇒ true（`>=` 的边界）；
    //   (0, UINT64_MAX) ⇒ false —— 差被 64 位回绕成 1。计划 §C-3.4 想要的「真实构造无符号回绕」
    //   在 uint64 下只有这个元组能做到；计划原文写的 (0, 0xFFFFFFFF) 在 uint64 下差是
    //   0xFFFFFFFF00000001 = 18446744069414584321，远大于 2000 ⇒ **true**，不是回绕（计划原文
    //   「差 = 1」是按 uint32 算的；该格由矩阵按 true 判）。
    const std::uint64_t T = 1000000ull;
    int pin_bad = 0;
    if (ngx_decide::kFeatureCreateRetryMinMs != 2000ull)
    {
        ++pin_bad;
        c.bad("A-4-pin", "kFeatureCreateRetryMinMs = " +
                             u64_dec_text(ngx_decide::kFeatureCreateRetryMinMs) +
                             " / 期望字面量 2000（阈值被改过；矩阵 oracle 也是 2000，两边一起改才可能漏过）");
    }
    if (ngx_decide::should_retry_create(true, false, T + 1999ull, T))
    {
        ++pin_bad;
        c.bad("A-4-pin", "(T+1999) 必须 false（差 1999 < 2000）：边界下方一格");
    }
    if (!ngx_decide::should_retry_create(true, false, T + 2000ull, T))
    {
        ++pin_bad;
        c.bad("A-4-pin", "(T+2000) 必须 true（差 2000 >= 2000）：边界本身");
    }
    if (ngx_decide::should_retry_create(true, false, 0ull, 0xFFFFFFFFFFFFFFFFull))
    {
        ++pin_bad;
        c.bad("A-4-pin", "(0, UINT64_MAX) 必须 false（差被回绕成 1）：真实 64 位回绕分支");
    }
    if (pin_bad == 0)
        std::printf("  A-4-pin：4 项定点断言一致（阈值==2000 / T+1999=false / T+2000=true / 回绕差=1 ⇒ false）\n");
    return executed;
}

// ===========================================================================
// A-5 跨 key 复用判据矩阵（oracle 逐行转录自 ensure_instance 基线 f880665:4713-4751）
// ===========================================================================
using ReuseFn = ngx_decide::ReuseAction (*)(const ngx_decide::ReuseFacts &);

const char *reuse_action_text(ngx_decide::ReuseAction a)
{
    switch (a)
    {
    case ngx_decide::ReuseAction::SameKey:
        return "SameKey";
    case ngx_decide::ReuseAction::CrossReuse:
        return "CrossReuse";
    case ngx_decide::ReuseAction::CrossReuseKeepFailLatch:
        return "CrossReuseKeepFailLatch";
    case ngx_decide::ReuseAction::CrossReuseSkipResources:
        return "CrossReuseSkipResources";
    case ngx_decide::ReuseAction::Rebuild:
        return "Rebuild";
    }
    return "??";
}

// oracle：**逐行转录**自壳侧控制流（M-1 起加入 feature_create_failed 锁存保持；不引用 ngx_decide 的枚举）：
//   :4713  if (g_inst.key_valid && g_inst.key == key) ⇒ SameKey（同 key，不经过任何门控）
//   :4733  if (!(cross_key_reuse() && g_inst.key_valid && 六项全等)) ⇒ Rebuild
//          if (!pool_ok) ⇒ CrossReuseSkipResources
//          if (!feature_ok) ⇒ feature_create_failed ? CrossReuseKeepFailLatch : CrossReuseSkipResources
//   :4766  否则真正复用
// 阈值/字段一律写字面量语义（不引用 ngx_decide 的枚举），避免「两边界一起改还是绿」。
const char *oracle_reuse_action(const ngx_decide::ReuseFacts &f)
{
    if (f.key_valid && f.key_equal)
        return "SameKey";
    if (!(f.cross_key_enabled && f.key_valid && f.geom_equal))
        return "Rebuild";
    if (!f.pool_ok)
        return "CrossReuseSkipResources";
    if (!f.feature_ok)
        return f.feature_create_failed ? "CrossReuseKeepFailLatch" : "CrossReuseSkipResources";
    return "CrossReuse";
}

// 一行 = 计划 §C-3.5 覆盖表的一行（壳侧粒度：尺寸/格式 4 档等价类 + pool 5 档）。
//   geom_class：0 = 六项全等 / 1 = 只 rw 不等 / 2 = 只 output_fmt 不等 / 3 = 四项全不等
//   pool      ：0 = 5 张全有 / 1 = 缺 color / 2 = 缺 output / 3 = 缺 2 张 / 4 = 全缺
// ★ 这两个整数**只存在于壳侧**：纯层只看到「六项全等」与「池可用」两个 bool。
struct ReuseRow
{
    bool cross_key_enabled;
    bool key_valid;
    bool key_equal;
    int geom_class;
    bool feature_ok;
    int pool;
    bool feature_create_failed;
    const char *note;
};

bool geom_equal_of(int geom_class)
{
    return geom_class == 0;
}

bool pool_ok_of(int pool)
{
    return pool == 0;
}

// 计划 §C-3.5 :627-650 的 22 行覆盖表（全为 feature_create_failed=false），顺序不变。
const ReuseRow kReuseRows[] = {
    {true, true, true, 2, true, 2, false, "1"},
    {false, false, false, 3, true, 0, false, "2"},
    {true, false, true, 1, false, 4, false, "3"},
    {false, true, false, 0, false, 3, false, "4"},
    {false, true, false, 1, true, 1, false, "5"},
    {true, false, false, 2, false, 1, false, "6"},
    {true, false, true, 0, true, 3, false, "7"},
    {true, true, true, 3, false, 0, false, "8"},
    {false, true, false, 2, true, 4, false, "9"},
    {false, false, false, 0, false, 2, false, "10"},
    {false, true, true, 0, false, 1, false, "11"},
    {true, false, false, 1, true, 0, false, "12"},
    {false, true, false, 3, false, 3, false, "13"},
    {false, true, false, 1, true, 3, false, "14"},
    {false, true, true, 3, false, 1, false, "15"},
    {true, true, true, 2, false, 3, false, "16"},
    {true, false, true, 1, false, 2, false, "17"},
    {true, true, false, 3, true, 4, false, "18"},
    {false, false, true, 0, false, 0, false, "19"},
    {true, false, true, 2, true, 0, false, "20"},
    {false, false, true, 0, false, 4, false, "21"},
    {true, true, true, 3, false, 2, false, "22"},
};
constexpr size_t kReuseRowCount = sizeof(kReuseRows) / sizeof(kReuseRows[0]);

// 定向 8 例：覆盖 CrossReuse / CrossReuseKeepFailLatch / CrossReuseSkipResources 及关键翻转边界。
const ReuseRow kReuseDirected[] = {
    {true, true, false, 0, true, 0, false, "D1 happy path ⇒ CrossReuse"},
    {true, true, false, 0, false, 0, false, "D2 翻 feature：feature 缺失且未锁存 ⇒ SkipResources"},
    {true, true, false, 0, true, 1, false, "D3 翻 pool：池缺一张 ⇒ SkipResources"},
    {true, true, false, 3, true, 0, false, "D4 翻 geom：六项不全等 ⇒ Rebuild"},
    {false, true, false, 0, true, 0, false, "D5 翻门控：NgxCrossKeyReuse=0 ⇒ Rebuild"},
    {true, false, false, 0, true, 0, false, "D6 翻 key_valid：实例没建过 ⇒ Rebuild"},
    {true, true, false, 0, false, 0, true, "D7 池完整 + feature 失败锁存 ⇒ CrossReuseKeepFailLatch（全 640 格唯一元组）"},
    {true, true, false, 0, false, 1, true, "D8 池缺一张 + feature 失败锁存 ⇒ CrossReuseSkipResources（缺池仍须重建）"},
};
constexpr size_t kReuseDirectedCount = sizeof(kReuseDirected) / sizeof(kReuseDirected[0]);

ngx_decide::ReuseFacts reuse_facts_of(const ReuseRow &r)
{
    return ngx_decide::ReuseFacts {
        .cross_key_enabled     = r.cross_key_enabled,
        .key_valid             = r.key_valid,
        .key_equal             = r.key_equal,
        .geom_equal            = geom_equal_of(r.geom_class),
        .feature_ok            = r.feature_ok,
        .pool_ok               = pool_ok_of(r.pool),
        .feature_create_failed = r.feature_create_failed,
    };
}

int compare_reuse_matrix(ReuseFn fn, bool dump, std::vector<std::string> &fails)
{
    int cases = 0;
    const ReuseRow *groups[] = {kReuseRows, kReuseDirected};
    const size_t counts[] = {kReuseRowCount, kReuseDirectedCount};
    const char *group_names[] = {"table", "directed"};
    for (int g = 0; g < 2; ++g)
    {
        for (size_t i = 0; i < counts[g]; ++i)
        {
            ++cases;
            const ReuseRow &row = groups[g][i];
            const ngx_decide::ReuseFacts facts = reuse_facts_of(row);
            const char *expect = oracle_reuse_action(facts);
            const ngx_decide::ReuseAction got = fn(facts);
            const char *got_text = reuse_action_text(got);
            if (dump)
                std::printf("    [A-5 %s %-2s] cross_key_enabled=%s key_valid=%s key_equal=%s geom_class=%d "
                            "feature=%s pool=%d feature_create_failed=%s => %s（期望 %s）\n",
                            group_names[g], row.note, bool_text(row.cross_key_enabled),
                            bool_text(row.key_valid), bool_text(row.key_equal), row.geom_class,
                            bool_text(row.feature_ok), row.pool, bool_text(row.feature_create_failed),
                            got_text, expect);
            if (std::strcmp(got_text, expect) != 0)
                fails.push_back(std::string("cand=A-5 field=action expected=") + expect + " actual=" +
                                got_text + " input={cross_key_enabled=" +
                                bool_text(row.cross_key_enabled) + ", key_valid=" +
                                bool_text(row.key_valid) + ", key_equal=" + bool_text(row.key_equal) +
                                ", geom_class=" + std::to_string(row.geom_class) + ", feature=" +
                                bool_text(row.feature_ok) + ", pool=" + std::to_string(row.pool) +
                                ", feature_create_failed=" + bool_text(row.feature_create_failed) +
                                ", geom_equal=" + bool_text(facts.geom_equal) + ", pool_ok=" +
                                bool_text(facts.pool_ok) + ", row=" + row.note + "}");
        }
    }
    return cases;
}

// 覆盖自检 + 域唯一性 pin：
//   ① 保持原 6 维（320 格、C(6,2)=15 个字段对 = 116 个 pair），22 行必须全覆盖；
//   ② 7 维 640 格穷举（纳入 feature_create_failed）：校验五出口分布精确值（SameKey=160, CrossReuse=2,
//      CrossReuseKeepFailLatch=1, CrossReuseSkipResources=17, Rebuild=460）且 22 行自身到不了中间三出口；
//   ③ 30 例在纯层坍缩成多少个不同的 7-bool 元组（< 30）。
bool check_reuse_domain_pin(Ctx &c)
{
    const int geom_dom = 4;
    const int pool_dom = 5;
    const int dom[6] = {2, 2, 2, geom_dom, 2, pool_dom};
    int cells = 1;
    for (const int d : dom)
        cells *= d;
    if (cells != 320)
        c.bad("A-5-pin", "壳侧 6 维事实域按 2×2×2×4×2×5 应为 320 格，实测 " + std::to_string(cells));
    // ① pair 覆盖（6 维）
    int pairs = 0;
    int uncovered = 0;
    std::string detail;
    for (int a = 0; a < 6; ++a)
    {
        for (int b = a + 1; b < 6; ++b)
        {
            int pair_total = 0;
            int pair_hit = 0;
            for (int va = 0; va < dom[a]; ++va)
            {
                for (int vb = 0; vb < dom[b]; ++vb)
                {
                    ++pairs;
                    ++pair_total;
                    bool hit = false;
                    for (size_t i = 0; i < kReuseRowCount && !hit; ++i)
                    {
                        const int vals[6] = {kReuseRows[i].cross_key_enabled ? 1 : 0,
                                             kReuseRows[i].key_valid ? 1 : 0,
                                             kReuseRows[i].key_equal ? 1 : 0, kReuseRows[i].geom_class,
                                             kReuseRows[i].feature_ok ? 1 : 0, kReuseRows[i].pool};
                        hit = (vals[a] == va) && (vals[b] == vb);
                    }
                    if (hit)
                        ++pair_hit;
                    else
                    {
                        ++uncovered;
                        detail += " (" + std::to_string(a) + "=" + std::to_string(va) + "," +
                                  std::to_string(b) + "=" + std::to_string(vb) + ")";
                    }
                }
            }
            if (pair_hit != pair_total)
                detail += " 字段对" + std::to_string(a) + "-" + std::to_string(b) + " 只覆盖 " +
                          std::to_string(pair_hit) + "/" + std::to_string(pair_total) + ";";
        }
    }
    std::printf("  A-5-pin ① pair 覆盖：C(6,2)=15 个字段对共 %d 个 pair，22 行覆盖 %d 个，未被覆盖 %d 个\n",
                pairs, pairs - uncovered, uncovered);
    if (pairs != 116)
        c.bad("A-5-pin", "字段对 pair 总数应为 116（4+4+8+4+10+4+8+4+10+8+4+10+8+20+10），实测 " +
                             std::to_string(pairs));
    if (uncovered != 0)
        c.bad("A-5-pin", "22 行没覆盖全部 pair，未覆盖 " + std::to_string(uncovered) + " 个:" + detail);
    // ② 640 格穷举（纳入第 7 维 fcf）：出口可达性与唯一性
    int outcome_count[5] = {0, 0, 0, 0, 0};
    int row_outcome_count[5] = {0, 0, 0, 0, 0};
    for (int ck = 0; ck < 2; ++ck)
        for (int kv = 0; kv < 2; ++kv)
            for (int ke = 0; ke < 2; ++ke)
                for (int gc = 0; gc < geom_dom; ++gc)
                    for (int fe = 0; fe < 2; ++fe)
                        for (int po = 0; po < pool_dom; ++po)
                            for (int fcf = 0; fcf < 2; ++fcf)
                            {
                                const ngx_decide::ReuseFacts f = ngx_decide::ReuseFacts {
                                    .cross_key_enabled     = ck != 0,
                                    .key_valid             = kv != 0,
                                    .key_equal             = ke != 0,
                                    .geom_equal            = geom_equal_of(gc),
                                    .feature_ok            = fe != 0,
                                    .pool_ok               = pool_ok_of(po),
                                    .feature_create_failed = fcf != 0,
                                };
                                const int idx = static_cast<int>(ngx_decide::instance_reuse(f));
                                if (idx < 0 || idx >= 5)
                                {
                                    c.bad("A-5-pin", "instance_reuse 返回了枚举域外的值 " + std::to_string(idx));
                                    return false;
                                }
                                ++outcome_count[idx];
                                for (size_t i = 0; i < kReuseRowCount; ++i)
                                {
                                    const int vals[7] = {kReuseRows[i].cross_key_enabled ? 1 : 0,
                                                         kReuseRows[i].key_valid ? 1 : 0,
                                                         kReuseRows[i].key_equal ? 1 : 0,
                                                         kReuseRows[i].geom_class,
                                                         kReuseRows[i].feature_ok ? 1 : 0,
                                                         kReuseRows[i].pool,
                                                         kReuseRows[i].feature_create_failed ? 1 : 0};
                                    if (vals[0] == ck && vals[1] == kv && vals[2] == ke && vals[3] == gc &&
                                        vals[4] == fe && vals[5] == po && vals[6] == fcf)
                                    {
                                        ++row_outcome_count[idx];
                                        break;
                                    }
                                }
                            }
    const int same_key = static_cast<int>(ngx_decide::ReuseAction::SameKey);
    const int cross = static_cast<int>(ngx_decide::ReuseAction::CrossReuse);
    const int keep_latch = static_cast<int>(ngx_decide::ReuseAction::CrossReuseKeepFailLatch);
    const int skip = static_cast<int>(ngx_decide::ReuseAction::CrossReuseSkipResources);
    const int rebuild = static_cast<int>(ngx_decide::ReuseAction::Rebuild);
    std::printf("  A-5-pin ② 640 格穷举出口分布：SameKey=%d CrossReuse=%d CrossReuseKeepFailLatch=%d "
                "CrossReuseSkipResources=%d Rebuild=%d（合计 %d）\n",
                outcome_count[same_key], outcome_count[cross], outcome_count[keep_latch],
                outcome_count[skip], outcome_count[rebuild],
                outcome_count[0] + outcome_count[1] + outcome_count[2] + outcome_count[3] +
                    outcome_count[4]);
    std::printf("  A-5-pin ② 22 行覆盖表自身到达：SameKey=%d CrossReuse=%d CrossReuseKeepFailLatch=%d "
                "CrossReuseSkipResources=%d Rebuild=%d\n",
                row_outcome_count[same_key], row_outcome_count[cross], row_outcome_count[keep_latch],
                row_outcome_count[skip], row_outcome_count[rebuild]);
    if (outcome_count[same_key] != 160 || outcome_count[cross] != 2 || outcome_count[keep_latch] != 1 ||
        outcome_count[skip] != 17 || outcome_count[rebuild] != 460)
        c.bad("A-5-pin", "640 格五出口分布不符期望（期望 160/2/1/17/460），实测 " +
                             std::to_string(outcome_count[same_key]) + "/" +
                             std::to_string(outcome_count[cross]) + "/" +
                             std::to_string(outcome_count[keep_latch]) + "/" +
                             std::to_string(outcome_count[skip]) + "/" +
                             std::to_string(outcome_count[rebuild]));
    if (row_outcome_count[cross] != 0 || row_outcome_count[keep_latch] != 0 || row_outcome_count[skip] != 0)
        c.bad("A-5-pin", "22 行覆盖表本不该到达 CrossReuse / CrossReuseKeepFailLatch / CrossReuseSkipResources，"
                         "实测 CrossReuse=" + std::to_string(row_outcome_count[cross]) +
                             " KeepFailLatch=" + std::to_string(row_outcome_count[keep_latch]) +
                             " SkipResources=" + std::to_string(row_outcome_count[skip]));
    // ③ 30 例在纯层坍缩成多少个不同的 7-bool 元组
    int distinct[128] = {0};
    int distinct_count = 0;
    for (size_t i = 0; i < kReuseRowCount + kReuseDirectedCount; ++i)
    {
        const ReuseRow &r = (i < kReuseRowCount) ? kReuseRows[i] : kReuseDirected[i - kReuseRowCount];
        const int bits = (r.cross_key_enabled ? 1 : 0) | (r.key_valid ? 2 : 0) | (r.key_equal ? 4 : 0) |
                         (geom_equal_of(r.geom_class) ? 8 : 0) | (r.feature_ok ? 16 : 0) |
                         (pool_ok_of(r.pool) ? 32 : 0) | (r.feature_create_failed ? 64 : 0);
        if (distinct[bits] == 0)
            ++distinct_count;
        ++distinct[bits];
    }
    std::printf("  A-5-pin ③ 30 例落到纯层只有 %d 个不同的 7-bool 元组（壳侧粒度 %zu 格；"
                "差额是 geom 4 档 / pool 5 档在进纯层前坍缩所致，不得说成 30 个不同决策）\n",
                distinct_count, kReuseRowCount + kReuseDirectedCount);
    if (distinct_count >= static_cast<int>(kReuseRowCount + kReuseDirectedCount))
        c.bad("A-5-pin", "30 例在纯层坍缩后应少于 30 个元组（壳侧粒度必然坍缩），实测 " +
                             std::to_string(distinct_count) + " 个：覆盖表被换成了纯层粒度构造");
    return true;
}

int run_reuse_matrix(bool dump, Ctx &c)
{
    c.note("--- A-5 复用判据矩阵（oracle 逐行转录自 ensure_instance f880665:4713-4751）---");
    if (dump)
        std::printf("    [A-5] 22 行 = 计划 §C-3.5 的 strength-2 覆盖表（覆盖壳侧事实域 320 格的 116 个 pair）；"
                    "6 例定向 = 从 CrossReuse 唯一可行元组逐位翻转（覆盖表自身到不了 CrossReuse / "
                    "SkipResources 两个出口）。\n");
    std::vector<std::string> fails;
    const int executed = compare_reuse_matrix(ngx_decide::instance_reuse, dump, fails);
    for (const std::string &one : fails)
        c.bad_line(one);
    std::printf("  A-5 矩阵执行 %d 例，失败 %zu 例（22 覆盖表 + 6 定向；壳侧事实域 320 = 2×2×2×4×2×5）\n",
                executed, fails.size());
    check_reuse_domain_pin(c);
    return executed;
}

// ===========================================================================
// A-6 双跑夹具：oracle（旧 zc_evaluate 闸门链逐行转录）+ 40 格矩阵 + A-6-pin
// ===========================================================================
// oracle 出处：1f3c563:Dx11FsrBridge/NgxBackend.cpp:3879-3950（zc_evaluate）。
//   ★ 逐 if 对应、不改写不合并：闸门六条的顺序（① 键=0 → ② 粘滞关闭 → ③ 后端非 ngx → ④ passthrough
//   → ⑤ 任一为空 → ⑥ 同一资源）与两段 else if（先 device 再 desc，最后 OM）都是判据本体。
const char *oracle_zc_config(bool zc_requested, bool sticky_disabled, bool backend_is_ngx, bool passthrough)
{
    if (!zc_requested)
        return "off";
    if (sticky_disabled)
        return "off";
    if (!backend_is_ngx)
        return "not_ngx";
    if (passthrough)
        return "passthrough";
    return "pass";
}

const char *oracle_zc_pointers(bool color_null, bool output_null, bool same_tex)
{
    if (color_null || output_null)
        return "null_tex";
    if (same_tex)
        return "same_tex";
    return "pass";
}

const char *oracle_zc_dir(bool device_ok, bool desc_ok, bool in_om_set)
{
    if (!device_ok)
        return "device";
    if (!desc_ok)
        return "desc_fail";
    if (in_om_set)
        return "om_bound";
    return "ok";
}

const char *zc_config_text(ngx_decide::ZcConfigGate v)
{
    switch (v)
    {
    case ngx_decide::ZcConfigGate::off:
        return "off";
    case ngx_decide::ZcConfigGate::not_ngx:
        return "not_ngx";
    case ngx_decide::ZcConfigGate::passthrough:
        return "passthrough";
    case ngx_decide::ZcConfigGate::pass:
        return "pass";
    }
    return "??";
}

const char *zc_pointer_text(ngx_decide::ZcPointerGate v)
{
    switch (v)
    {
    case ngx_decide::ZcPointerGate::null_tex:
        return "null_tex";
    case ngx_decide::ZcPointerGate::same_tex:
        return "same_tex";
    case ngx_decide::ZcPointerGate::pass:
        return "pass";
    }
    return "??";
}

const char *zc_dir_text(ngx_decide::ZcDir v)
{
    switch (v)
    {
    case ngx_decide::ZcDir::device:
        return "device";
    case ngx_decide::ZcDir::desc_fail:
        return "desc_fail";
    case ngx_decide::ZcDir::om_bound:
        return "om_bound";
    case ngx_decide::ZcDir::ok:
        return "ok";
    }
    return "??";
}

std::string zc_config_facts_text(const ngx_decide::ZcConfigFacts &f)
{
    return "input={zc_requested=" + std::string(bool_text(f.zc_requested)) +
           ", zc_sticky_disabled=" + bool_text(f.zc_sticky_disabled) +
           ", backend_is_ngx=" + bool_text(f.backend_is_ngx) +
           ", passthrough=" + bool_text(f.passthrough) + "}";
}

std::string zc_pointer_facts_text(const ngx_decide::ZcPointerFacts &f)
{
    return "input={color_null=" + std::string(bool_text(f.color_null)) +
           ", output_null=" + bool_text(f.output_null) +
           ", same_tex=" + bool_text(f.same_tex) + "}";
}

// 三张**字面量**期望表（不调 oracle、不调纯层）—— 与 oracle 互为第二证人：只比 oracle 时，
//   「oracle 与实现一起被改宽」仍全绿（AGENTS.md §三 #21 的形态）。位序写死在下面，矩阵的循环
//   顺序必须与之一致；改任一处都要同步改表头注释。
//   配置闸门 16：i = zc_requested*8 + zc_sticky_disabled*4 + backend_is_ngx*2 + passthrough。
const char *const kZcGateExpect[16] = {
    "off", "off", "off", "off", "off", "off", "off", "off", // ① 键=0：后三闸门被短路
    "not_ngx", "not_ngx",                                  // ③ 后端非 ngx；④ 因 ③ 先中而不可达
    "pass", "passthrough",                                 // ④ false ⇒ 全过 / true ⇒ passthrough
    "off", "off", "off", "off",                        // ② 粘滞关闭：压过 ③④（M2 钉的就是这条）
};
//   指针闸门（空/同纹理）8：i = color_null*4 + output_null*2 + same_tex。
//   同时为 true 的格保留：⑤ 的 || 一定先于 ⑥，纯层按顺序返回 null_tex，这条短路顺序本身要断言。
const char *const kZcNullExpect[8] = {
    "pass", "same_tex", "null_tex", "null_tex", "null_tex", "null_tex", "null_tex", "null_tex",
};
//   方向 8：i = device_ok*4 + desc_ok*2 + in_om_set；颜色/输出两个调用点**共用**同一张表。
const char *const kZcDirExpect[8] = {
    "device", "device", "device", "device", // ① !device_ok：desc/in_om 不再被消费
    "desc_fail", "desc_fail",                  // ② !desc_ok（壳侧 zc_texture_ok 已写好具体原因）
    "ok", "om_bound",                          // ③ 全过；in_om_set=true ⇒ om_bound（输出组是防御性输入）
};

using ZcConfigFn = ngx_decide::ZcConfigGate (*)(const ngx_decide::ZcConfigFacts &);
using ZcPointerFn = ngx_decide::ZcPointerGate (*)(const ngx_decide::ZcPointerFacts &);
using ZcDirFn = ngx_decide::ZcDir (*)(bool, bool, bool);

void push_zc_fail(std::vector<std::string> &fails, const char *field, const char *expected,
                  const char *actual, const std::string &input, const std::string &cell)
{
    fails.push_back(std::string("cand=A-6 field=") + field + " expected=" + expected + " actual=" +
                    actual + " " + input + " cell=" + cell);
}

// 40 例 = 配置闸门 16 + 指针闸门 8 + 方向 8 × 2 个调用点。每格比**两个**期望（oracle + 字面量表）。
// ★ 口径（计划 §C-3.6 的 R-T 段，不得说成「40 个不同的纯层决策组合」）：
//   前 24 格 = 纯层真覆盖（配置闸门 16 + 指针闸门 8）；后 16 格 = 同一 3-bool 域 × 2 个调用点，
//   第二组 8 格是**重放**（调用点接线），只对应壳侧第二个 inst.zc_reason_* 写入点，不增加纯层覆盖。
// ★ 输出方向 in_om_set=true 那一格按纯层语义期望 om_bound（与颜色方向同值），登记为**防御性输入**：
//   壳侧恒传 false 这件事夹具看不到（夹具只拿得到源码文本、拿不到实参）⇒ 由账本条目钉那一行实参。
int compare_zc_matrix(ZcConfigFn cfg_fn, ZcPointerFn ptr_fn, ZcDirFn dir_fn, bool dump,
                      std::vector<std::string> &fails)
{
    int cases = 0;
    // 第 1 段：配置闸门 16 格
    for (int req = 0; req <= 1; ++req)
    {
        for (int sticky = 0; sticky <= 1; ++sticky)
        {
            for (int backend = 0; backend <= 1; ++backend)
            {
                for (int pass = 0; pass <= 1; ++pass)
                {
                    ++cases;
                    const int idx = req * 8 + sticky * 4 + backend * 2 + pass;
                    ngx_decide::ZcConfigFacts f;
                    f.zc_requested = req != 0;
                    f.zc_sticky_disabled = sticky != 0;
                    f.backend_is_ngx = backend != 0;
                    f.passthrough = pass != 0;
                    const char *exp_o = oracle_zc_config(f.zc_requested, f.zc_sticky_disabled,
                                                         f.backend_is_ngx, f.passthrough);
                    const char *exp_l = kZcGateExpect[idx];
                    const char *got = zc_config_text(cfg_fn(f));
                    const std::string input = zc_config_facts_text(f);
                    const std::string cell = "gate" + std::to_string(idx);
                    if (std::strcmp(got, exp_o) != 0)
                        push_zc_fail(fails, "config", exp_o, got, input, cell);
                    if (std::strcmp(got, exp_l) != 0)
                        push_zc_fail(fails, "config_literal", exp_l, got, input, cell);
                    else if (dump)
                        std::printf("    [A-6 gate %2d] zc_requested=%s sticky=%s backend_is_ngx=%s "
                                    "passthrough=%s => %s（期望 %s）\n",
                                    idx, bool_text(f.zc_requested), bool_text(f.zc_sticky_disabled),
                                    bool_text(f.backend_is_ngx), bool_text(f.passthrough), got, exp_o);
                }
            }
        }
    }
    // 第 2 段：指针闸门（空/同纹理）8 格
    for (int color_null = 0; color_null <= 1; ++color_null)
    {
        for (int output_null = 0; output_null <= 1; ++output_null)
        {
            for (int same_tex = 0; same_tex <= 1; ++same_tex)
            {
                ++cases;
                const int idx = color_null * 4 + output_null * 2 + same_tex;
                ngx_decide::ZcPointerFacts f;
                f.color_null = color_null != 0;
                f.output_null = output_null != 0;
                f.same_tex = same_tex != 0;
                const char *exp_o = oracle_zc_pointers(f.color_null, f.output_null, f.same_tex);
                const char *exp_l = kZcNullExpect[idx];
                const char *got = zc_pointer_text(ptr_fn(f));
                const std::string input = zc_pointer_facts_text(f);
                const std::string cell = "null" + std::to_string(idx);
                if (std::strcmp(got, exp_o) != 0)
                    push_zc_fail(fails, "pointers", exp_o, got, input, cell);
                if (std::strcmp(got, exp_l) != 0)
                    push_zc_fail(fails, "pointers_literal", exp_l, got, input, cell);
                else if (dump)
                    std::printf("    [A-6 null %d] color_null=%s output_null=%s same_tex=%s => %s（期望 %s）\n",
                                idx, bool_text(f.color_null), bool_text(f.output_null),
                                bool_text(f.same_tex), got, exp_o);
            }
        }
    }
    // 第 3 段：方向 8 格 × 2 个调用点（颜色 :3919-3939 / 输出 :3943-3950）
    const char *const sites[2] = {"color", "output"};
    for (int s = 0; s < 2; ++s)
    {
        for (int dev = 0; dev <= 1; ++dev)
        {
            for (int desc = 0; desc <= 1; ++desc)
            {
                for (int om = 0; om <= 1; ++om)
                {
                    ++cases;
                    const int idx = dev * 4 + desc * 2 + om;
                    const char *exp_o = oracle_zc_dir(dev != 0, desc != 0, om != 0);
                    const char *exp_l = kZcDirExpect[idx];
                    const char *got = zc_dir_text(dir_fn(dev != 0, desc != 0, om != 0));
                    const std::string input = std::string("input={site=") + sites[s] +
                                              ", device_ok=" + bool_text(dev != 0) + ", desc_ok=" +
                                              bool_text(desc != 0) + ", in_om_set=" +
                                              bool_text(om != 0) + "}";
                    const std::string cell = std::string("dir_") + sites[s] + std::to_string(idx);
                    if (std::strcmp(got, exp_o) != 0)
                        push_zc_fail(fails, "dir", exp_o, got, input, cell);
                    if (std::strcmp(got, exp_l) != 0)
                        push_zc_fail(fails, "dir_literal", exp_l, got, input, cell);
                    else if (dump)
                        std::printf("    [A-6 dir %s %d] device_ok=%s desc_ok=%s in_om_set=%s => %s"
                                    "（期望 %s）\n",
                                    sites[s], idx, bool_text(dev != 0), bool_text(desc != 0),
                                    bool_text(om != 0), got, exp_o);
                }
            }
        }
    }
    return cases;
}

// A-6-pin：出口覆盖表（每个出口被多少格覆盖、有没有出口从不出现）—— 机械数，不写死结论。
//   为什么独立于矩阵：矩阵逐格比「本格值对不对」，看不出「某个出口整段没被走到」；枚举的 6 / 4 个
//   出口若有一个从不出现，那个分支的判据就是零覆盖。矩阵已逐格证明「实测 == 表」，故分布按表统计
//   （表与实测脱节时矩阵先红）；两个调用点各按 8 格统计，用于拆出颜色/输出两组。
bool check_zc_exit_coverage(Ctx &c)
{
    const char *const early_names[6] = {"off", "not_ngx", "passthrough", "null_tex", "same_tex", "pass"};
    int early_count[6] = {0, 0, 0, 0, 0, 0};
    bool table_ok = true;
    auto add_early = [&](const char *text) {
        int k = -1;
        for (int i = 0; i < 6; ++i)
            if (std::strcmp(early_names[i], text) == 0)
                k = i;
        if (k < 0)
        {
            table_ok = false;
            c.bad("A-6-pin", std::string("期望表出现非法出口名: ") + text);
            return;
        }
        ++early_count[k];
    };
    for (int i = 0; i < 16; ++i)
        add_early(kZcGateExpect[i]);
    for (int i = 0; i < 8; ++i)
        add_early(kZcNullExpect[i]);
    // 24 格的出口分布（字面量，不由 oracle 推）：二次独立断言 —— 矩阵坏了这里也会红。
    const int early_want[6] = {12, 2, 1, 6, 1, 2};
    std::printf("  A-6-pin 纯层 24 格出口分布：off=%d not_ngx=%d passthrough=%d null_tex=%d same_tex=%d "
                "pass=%d\n",
                early_count[0], early_count[1], early_count[2], early_count[3], early_count[4],
                early_count[5]);
    for (int k = 0; k < 6; ++k)
    {
        if (early_count[k] != early_want[k])
            c.bad("A-6-pin", std::string("纯层出口 ") + early_names[k] + " 覆盖 " +
                                 std::to_string(early_count[k]) + " 格 / 期望 " +
                                 std::to_string(early_want[k]) +
                                 " 格：期望表被改过，或短路顺序变了（某出口被吞掉）");
        if (early_count[k] == 0)
            c.bad("A-6-pin", std::string("纯层出口 ") + early_names[k] +
                                 " 从不出现：该分支零覆盖，判据不成立");
    }
    std::printf("  A-6-pin 纯层 6 个出口全部出现（0 个从不出现）；24 格 = 闸门 16 + 空/同纹理 8\n");

    const char *const dir_names[4] = {"device", "desc_fail", "om_bound", "ok"};
    int dir_count[4] = {0, 0, 0, 0};
    auto add_dir = [&](const char *text) {
        int k = -1;
        for (int i = 0; i < 4; ++i)
            if (std::strcmp(dir_names[i], text) == 0)
                k = i;
        if (k < 0)
        {
            table_ok = false;
            c.bad("A-6-pin", std::string("期望表出现非法方向出口名: ") + text);
            return;
        }
        ++dir_count[k];
    };
    for (int i = 0; i < 8; ++i)
        add_dir(kZcDirExpect[i]);
    // 单个调用点的分布（字面量）：device 4 / desc_fail 2 / om_bound 1 / ok 1；两个调用点各一遍。
    const int dir_want[4] = {4, 2, 1, 1};
    std::printf("  A-6-pin 方向 8 格/调用点：颜色 device=%d desc_fail=%d om_bound=%d ok=%d；"
                "输出 device=%d desc_fail=%d om_bound=%d ok=%d\n",
                dir_count[0], dir_count[1], dir_count[2], dir_count[3], dir_count[0], dir_count[1],
                dir_count[2], dir_count[3]);
    for (int k = 0; k < 4; ++k)
    {
        if (dir_count[k] != dir_want[k])
            c.bad("A-6-pin", std::string("方向出口 ") + dir_names[k] + " 覆盖 " +
                                 std::to_string(dir_count[k]) + " 格 / 期望 " +
                                 std::to_string(dir_want[k]) + " 格（每个调用点）");
        if (dir_count[k] == 0)
            c.bad("A-6-pin", std::string("方向出口 ") + dir_names[k] +
                                 " 从不出现：该分支零覆盖，判据不成立");
    }
    std::printf("  A-6-pin 方向 4 个出口全部出现；16 格 = 8 格 × 2 个调用点，om_bound 的 1 格在输出组是"
                "防御性输入（壳侧恒传 false，账本钉那一行实参）\n");
    return table_ok;
}

int run_zc_matrix(bool dump, Ctx &c)
{
    c.note("--- A-6 零拷贝矩阵（纯层 24 格 + 调用点接线 16 格；oracle 转录自 zc_evaluate 1f3c563:3879-3950）---");
    if (dump)
        std::printf("    [A-6] 40 例 = 闸门 16 + 空/同纹理 8（纯层真覆盖 24）+ 方向 8 × 2 个调用点；"
                    "第二组 8 例是同一 3-bool 域的重放，只对应壳侧第二个 inst.zc_reason_* 写入点。\n");
    std::vector<std::string> fails;
    const int executed =
        compare_zc_matrix(ngx_decide::zc_gate_config, ngx_decide::zc_gate_pointers,
                          ngx_decide::zc_decide_dir, dump, fails);
    for (const std::string &one : fails)
        c.bad_line(one);
    std::printf("  A-6 矩阵执行 %d 例，失败 %zu 例（16 + 8 + 8×2；纯层 24 格 + 调用点接线 16 格）\n",
                executed, fails.size());
    check_zc_exit_coverage(c);
    return executed;
}
// 测试内自钉：oracle 是手抄本，必须证明它没有被静默改宽 / 改成别的串。做法：运行时读**本文件自身**，
//   截取 oracle_resolve_is_hdr 的函数体（到下一个顶格 } 为止），跳过整行注释后统计 4 个字面量与
//   关键阈值的出现次数。为什么不复用 load_text：本文件含带转义引号的字符串，通用剥注释器的
//   「引号必须成偶数 / 串内没有 //」前提对测试文件自身不成立（那是给纯层头用的）。
bool check_oracle_selfpin(const std::string &dir, Ctx &c)
{
    const std::string path = dir + "/NgxDecisionsTest.cpp";
    std::ifstream in(path, std::ios::binary);
    if (!in)
    {
        c.bad("A-1-pin", "无法打开自钉源文件 " + path + "（源码目录实参对不对？）");
        return false;
    }
    std::vector<std::string> all;
    std::string line;
    while (std::getline(in, line))
    {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        all.push_back(line);
    }
    size_t begin = std::string::npos;
    for (size_t i = 0; i < all.size(); ++i)
    {
        if (all[i].find("OracleOut oracle_resolve_is_hdr(") != std::string::npos)
        {
            begin = i;
            break;
        }
    }
    size_t end = std::string::npos;
    if (begin != std::string::npos)
    {
        for (size_t i = begin + 1; i < all.size(); ++i)
        {
            if (all[i] == "}")
            {
                end = i;
                break;
            }
        }
    }
    if (begin == std::string::npos || end == std::string::npos)
    {
        c.bad("A-1-pin", "在 NgxDecisionsTest.cpp 里截不到 oracle_resolve_is_hdr 的函数体（自钉目标不存在）");
        return false;
    }
    std::string body;
    for (size_t i = begin; i <= end; ++i)
    {
        size_t p = 0;
        while (p < all[i].size() && (all[i][p] == ' ' || all[i][p] == '\t'))
            ++p;
        if (p + 1 < all[i].size() && all[i][p] == '/' && all[i][p + 1] == '/')
            continue;
        body += all[i];
        body += '\n';
    }
    struct Pin
    {
        const char *needle;
        int expected;
        const char *what;
    };
    const Pin pins[] = {
        {"\"forced-on\"", 1, "\"forced-on\""},
        {"\"forced-off\"", 1, "\"forced-off\""},
        {"\"invalid-fallback\"", 1, "\"invalid-fallback\""},
        {"(hdr_mode == 1)", 1, "阈值 mode==1"},
    };
    int bad = 0;
    for (const Pin &pin : pins)
    {
        const size_t n = count_sub(body, pin.needle);
        std::printf("  A-1-pin %-24s 实测 %zu 次（期望 %d）\n", pin.what, n, pin.expected);
        if (static_cast<int>(n) != pin.expected)
        {
            ++bad;
            c.bad("A-1-pin", std::string("oracle 里的 ") + pin.what + " 出现 " + std::to_string(n) +
                                  " 次（期望 " + std::to_string(pin.expected) + "）：转录被改动或复制粘贴漂移");
        }
    }
    if (bad == 0)
        std::printf("  A-1-pin：4 项字面量/阈值计数与基线一致\n");
    return bad == 0;
}

// ---- 变异自证用的「内存副本」候选（不写盘、不参与正常运行）----
// A-1-M1：与 ngx_decide::hdr_value 相比只把 `return hdr_mode == 1;` 改成 `return false;`。
//   这是 3 例矩阵上唯一能**恰好红 1 格**的单行变异（hdr_mode=1 expected=true actual=false）；
//   0 / 2 两格本来就期望 false，仍绿。不要用 `!= 1`（那会 3 格全红，证不到定位能力）。
//   （编号带候选前缀：计划 §C-6 的全局编号里 M-1…M-6 按候选分配，裸 M-n 一落地就与后续批次撞名。）
bool hdr_value_mut_never(int hdr_mode)
{
    (void)hdr_mode;
    return false;
}

// A-1-M2：与 ngx_decide::hdr_source_name 相比只把 "forced-on" 改成 "forcedOn"。
//   期望**红 2 格**（(1,false) 与 (1,true) 都返回 forced-on）—— 矩阵里 0 号位是决策、1 号位是
//   来源串，两格同时覆盖「优先级钉住」这一条。
const char *hdr_source_name_mut_forced_on(int hdr_mode, bool invalid_fallback)
{
    if (hdr_mode == 1)
        return "forcedOn";
    return invalid_fallback ? "invalid-fallback" : "forced-off";
}

// A-3-M1：与 ngx_decide::flags_input_bits 相比只把 depth_inverted 的位写成 1u<<0（与 is_hdr 撞位）。
unsigned flags_input_bits_mut_dup_bit(bool is_hdr, bool depth_inverted, bool mv_jittered)
{
    unsigned bits = 0;
    if (is_hdr)
        bits |= 1u << 0;
    if (depth_inverted)
        bits |= 1u << 0;   // ← 本应是 1u << 1
    if (mv_jittered)
        bits |= 1u << 2;
    return bits;
}

// A-3-M2：与 ngx_decide::flags_input_bits 相比把三条 |= 改成覆盖（后写者赢）。
unsigned flags_input_bits_mut_overwrite(bool is_hdr, bool depth_inverted, bool mv_jittered)
{
    unsigned bits = is_hdr ? 1u << 0 : 0u;
    if (depth_inverted)
        bits = 1u << 1;
    if (mv_jittered)
        bits = 1u << 2;
    return bits;
}

// A-4-M1：与 ngx_decide::should_retry_create 相比只把 `>=` 改成 `>`（计划 §C-6 M-3 的那条）。
bool should_retry_create_mut_gt(bool key_valid, bool key_equal, std::uint64_t now_ms,
                                std::uint64_t fail_tick)
{
    if (!key_valid)
        return false;
    if (key_equal)
        return false;
    return (now_ms - fail_tick) > ngx_decide::kFeatureCreateRetryMinMs;
}

// A-4-M2：与 ngx_decide::is_retry_eligible_rc 相比把白名单常量写成 0xBAD0000B（S-81 点名
//   「不该重试」的那个 rc）—— 抓「白名单被换成任意一个 rc」这类单点错。
bool is_retry_eligible_rc_mut_0b(unsigned rc)
{
    return rc == 0xBAD0000Bu;
}

// A-5-M1：把同 key 判据挪到门控之后（等价于把 :4713 的快速路径搬到 :4733 的条件后面）。
//   抓到的是**顺序**：cross_key_reuse()=0 的机器上「key 没变」也会落到重建 ⇒ 每帧 destroy+create，
//   而不是「只多打一条日志」。计划 §A-5 的 R-3 裁决就是这一条。
ngx_decide::ReuseAction instance_reuse_mut_gate_first(const ngx_decide::ReuseFacts &f)
{
    if (!f.cross_key_enabled || !f.key_valid)
        return ngx_decide::ReuseAction::Rebuild;
    if (f.key_valid && f.key_equal)
        return ngx_decide::ReuseAction::SameKey;
    if (!f.geom_equal)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.pool_ok)
        return ngx_decide::ReuseAction::CrossReuseSkipResources;
    if (!f.feature_ok)
        return f.feature_create_failed
                   ? ngx_decide::ReuseAction::CrossReuseKeepFailLatch
                   : ngx_decide::ReuseAction::CrossReuseSkipResources;
    return ngx_decide::ReuseAction::CrossReuse;
}

// A-5-M2：把资源校验的 `||` 写成 `&&`（只有 feature 与池**同时**失效才放弃复用）。
//   抓到的是「只判了 feature、漏了池」这一族单点错 —— 池缺一张时仍会去 EvaluateFeature。
ngx_decide::ReuseAction instance_reuse_mut_and_resources(const ngx_decide::ReuseFacts &f)
{
    if (f.key_valid && f.key_equal)
        return ngx_decide::ReuseAction::SameKey;
    if (!f.cross_key_enabled || !f.key_valid)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.geom_equal)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.feature_ok && !f.pool_ok)
        return ngx_decide::ReuseAction::CrossReuseSkipResources;
    return ngx_decide::ReuseAction::CrossReuse;
}

// A-5-M7：删掉 feature_create_failed 锁存保持分支（退回旧行为：!feature_ok 一律 SkipResources）。
ngx_decide::ReuseAction instance_reuse_mut_no_fail_latch(const ngx_decide::ReuseFacts &f)
{
    if (f.key_valid && f.key_equal)
        return ngx_decide::ReuseAction::SameKey;
    if (!f.cross_key_enabled || !f.key_valid)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.geom_equal)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.pool_ok || !f.feature_ok)
        return ngx_decide::ReuseAction::CrossReuseSkipResources;
    return ngx_decide::ReuseAction::CrossReuse;
}

// A-5-M8：把 !feature_ok && feature_create_failed 判在 !pool_ok 之前（缺池却保留锁存不重建）。
ngx_decide::ReuseAction instance_reuse_mut_latch_before_pool(const ngx_decide::ReuseFacts &f)
{
    if (f.key_valid && f.key_equal)
        return ngx_decide::ReuseAction::SameKey;
    if (!f.cross_key_enabled || !f.key_valid)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.geom_equal)
        return ngx_decide::ReuseAction::Rebuild;
    if (!f.feature_ok && f.feature_create_failed)
        return ngx_decide::ReuseAction::CrossReuseKeepFailLatch;
    if (!f.pool_ok || !f.feature_ok)
        return ngx_decide::ReuseAction::CrossReuseSkipResources;
    return ngx_decide::ReuseAction::CrossReuse;
}

// A-6-M1：删掉 zc_decide_dir 的 in_om_set 分支（OM 绑定被当成可复用）。
//   实测红 4 条 = 颜色/输出各 2 条（i=7 格；oracle 与字面量两条断言各报一条）；第一条是颜色组。
//   注：该变异同时证明「输出组那 8 格」不是纯摆设 —— 第二组红行对应壳侧第二个写入点。
ngx_decide::ZcDir zc_decide_dir_mut_no_om(bool device_ok, bool desc_ok, bool in_om_set)
{
    (void)in_om_set;
    if (!device_ok)
        return ngx_decide::ZcDir::device;
    if (!desc_ok)
        return ngx_decide::ZcDir::desc_fail;
    return ngx_decide::ZcDir::ok;
}

// A-6-M2：把 ③（后端非 ngx）判在 ②（粘滞关闭）前面 —— 短路次序被重排。
//   实测红 4 条 = i=12,13（req=1 ∧ sticky=1 ∧ backend=0：原顺序先中 ② ⇒ off；换序后先中 ③ ⇒ not_ngx）。
//   ★ 「键=0」那 8 格与「粘滞关闭但 backend=ngx」的 i=14,15 都不红，说明这条变异抓的是**次序**而不是
//   某个出口写错 —— 与计划 §A-6 的「不许把 ② 判在 ① 前面」同一条不变式。
ngx_decide::ZcConfigGate zc_gate_config_mut_sticky_after_backend(const ngx_decide::ZcConfigFacts &f)
{
    if (!f.zc_requested)
        return ngx_decide::ZcConfigGate::off;
    if (!f.backend_is_ngx)
        return ngx_decide::ZcConfigGate::not_ngx;
    if (f.zc_sticky_disabled)
        return ngx_decide::ZcConfigGate::off;
    if (f.passthrough)
        return ngx_decide::ZcConfigGate::passthrough;
    return ngx_decide::ZcConfigGate::pass;
}

// A-1-M3 / A-1-M4 的账本变异入口（定义在下方 L1 段，与 --ledger 共用 evaluate_side_effects）。
bool run_ledger_mutation(const std::string &dir, const char *from, const char *to,
                         std::vector<std::string> &fails, std::string &err);
bool run_ledger_move_mutation(const std::string &dir, const char *block, const char *anchor,
                              std::vector<std::string> &fails, std::string &err);

bool run_decision_selftest(const std::string &dir)
{
    std::printf("=== NgxDecisionsTest --selfcheck（A-1 + A-3 + A-4 + A-5 + A-6 变异自证）===\n");
    int checks = 0;
    int failures = 0;
    auto expect_red = [&](const std::vector<std::string> &fails, const char *field,
                          const char *expected_actual, const char *input_part, const char *what) {
        ++checks;
        if (fails.empty())
        {
            ++failures;
            std::printf("  FAIL [%s] 期望红、实测全绿（变异未被夹具抓到）\n", what);
            return;
        }
        std::printf("  FAIL %s\n", fails[0].c_str());
        ++checks;
        if (fails[0].find(field) == std::string::npos)
        {
            ++failures;
            std::printf("  FAIL [%s] 红行缺字段定位 \"%s\"\n", what, field);
        }
        ++checks;
        if (fails[0].find(expected_actual) == std::string::npos)
        {
            ++failures;
            std::printf("  FAIL [%s] 红行缺 expected/actual \"%s\"\n", what, expected_actual);
        }
        ++checks;
        if (fails[0].find(input_part) == std::string::npos)
        {
            ++failures;
            std::printf("  FAIL [%s] 红行缺输入元组 \"%s\"\n", what, input_part);
        }
        if (fails[0].find(field) != std::string::npos &&
            fails[0].find(expected_actual) != std::string::npos &&
            fails[0].find(input_part) != std::string::npos)
            std::printf("  [%s] caught（期望红、实测红，字段定位齐全）\n", what);
    };

    {
        std::vector<std::string> fails;
        const int cases = compare_hdr_matrix(hdr_value_mut_never, ngx_decide::hdr_source_name, false, fails);
        std::printf("  [A-1-M1] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=hdr", "expected=true actual=false",
                   "input={hdr_mode=1}",
                   "A-1-M1 hdr_value 恒 false");
        if (fails.size() != 1)
        {
            ++failures;
            std::printf("  FAIL [A-1-M1] 只红 1 格：实测 %zu 格\n", fails.size());
        }
    }
    {
        std::vector<std::string> fails;
        const int cases =
            compare_hdr_matrix(ngx_decide::hdr_value, hdr_source_name_mut_forced_on, false, fails);
        std::printf("  [A-1-M2] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=src", "expected=\"forced-on\" actual=\"forcedOn\"",
                   "input={hdr_mode=1, invalid=false}",
                   "A-1-M2 forced-on→forcedOn");
        // 2 格：hdr_mode=1 的两格来源串都取自同一分支 ⇒ 改一处必红两格（计划 §3.1 已复算）。
        if (fails.size() != 2)
        {
            ++failures;
            std::printf("  FAIL [A-1-M2] 应红 2 格：实测 %zu 格\n", fails.size());
        }
    }
    // A-1-M3/M4/M5/M6 已随本批删除：M3/M4 变异的是 dc 的条件读，M5/M6 变异的是壳侧 forced 分支与
    //   g_hdr 回写 —— 这两处代码与两个 HDR 探测原子（显示器状态 / 预计算缓存）一起被删掉了，
    //   变异锚点不存在。契约变更本身由 7 格矩阵 + 2 条账本覆盖。
    {
        std::vector<std::string> fails;
        const int cases = compare_flags_matrix(flags_input_bits_mut_dup_bit, false, fails);
        std::printf("  [A-3-M1] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=bits", "expected=0x2 actual=0x1",
                   "input={is_hdr=false, depth_inverted=true, mv_jittered=false}",
                   "A-3-M1 位常量 1u<<1 → 1u<<0");
    }
    {
        std::vector<std::string> fails;
        const int cases = compare_flags_matrix(flags_input_bits_mut_overwrite, false, fails);
        std::printf("  [A-3-M2] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=bits", "expected=0x6 actual=0x4",
                   "input={is_hdr=false, depth_inverted=true, mv_jittered=true}",
                   "A-3-M2 三条 |= 改成覆盖");
    }
    // A-3-M3 / A-3-M4：变异方向对准**壳侧 cf 段**（map_create_flags 的输入读取）—— 这不是纯函数变异，
    //   而是直接改 NgxBackend.cpp 的剥注释文本（账本扫的就是它）。审核实测：在补第三站点条目之前，
    //   「删读 / 换序 / 条件读」施加在 cf 段时全套判据仍绿（depth 计数 3→2 仍 ALL PASS）⇒ 这两条是
    //   该缺口的机械见证：期望第三条条目首红、且只有它红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(dir, "cf.depth_inverted = ffx12::depth_inverted();",
                                                  "cf.depth_inverted = false;", fails, err);
        if (!err.empty())
            std::printf("  [A-3-M3] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-3-M3] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-3", "expected=1 actual=0",
                   "cf.depth_inverted = ffx12::depth_inverted();", "A-3-M3 cf 读改成 false（删读）");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-3-M3] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "cf.depth_inverted = ffx12::depth_inverted();\n    cf.mv_jittered    = "
            "ffx12::motion_vectors_jittered();",
            "cf.mv_jittered    = ffx12::motion_vectors_jittered();\n    cf.depth_inverted = "
            "ffx12::depth_inverted();",
            fails, err);
        if (!err.empty())
            std::printf("  [A-3-M4] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-3-M4] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-3", "expected=1 actual=0",
                   "cf.mv_jittered    = ffx12::motion_vectors_jittered();", "A-3-M4 cf 两读顺序互换");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-3-M4] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-4-M1：`>=` → `>`。实测红 6 条，全部落在 T+2000 组且 key_valid=true 且 key_equal=false：
    //   5 个 rc 各红一条 field=should_retry（其中 4 个非白名单 rc 的复合值不变，只有 should_retry 变），
    //   加上白名单 rc 的 1 条复合值 field=retry。第一条红行是 field=retry，与计划 §C-6 M-3 对齐。
    {
        std::vector<std::string> fails;
        const int cases =
            compare_retry_matrix(ngx_decide::is_retry_eligible_rc, should_retry_create_mut_gt, false, fails);
        std::printf("  [A-4-M1] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=retry", "expected=true actual=false",
                   "input={rc=0xBAD00010, key_valid=true, key_equal=false, now_ms=0xF4A10, "
                   "fail_tick=0xF4240, elapsed=2000}",
                   "A-4-M1 >= → >");
    }
    // A-4-M2：白名单 rc 常量 → 0xBAD0000B。白名单格 rc_eligible 变红（复合值不变，因为 rc 不白名单
    //   时复合本来就是 false）⇒ 这条同时证明「只断言复合值」抓不到白名单写错。
    {
        std::vector<std::string> fails;
        const int cases = compare_retry_matrix(is_retry_eligible_rc_mut_0b,
                                               ngx_decide::should_retry_create, false, fails);
        std::printf("  [A-4-M2] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=rc_eligible", "expected=true actual=false",
                   "input={rc=0xBAD00010, key_valid=false, key_equal=false, now_ms=0xF4240, "
                   "fail_tick=0xF4240, elapsed=0}",
                   "A-4-M2 白名单 rc → 0xBAD0000B");
    }

    // A-4-M3 / M4 / M5（2026-11-30 审核补）：账本变异入口，直接改 NgxBackend.cpp 的剥注释文本（与 --ledger
    //   共用同一套 evaluate_side_effects）。A-4-M1/M2 已被上面的纯层矩阵变异占用，按 A-1 先例续号。
    //   三条对准的正是「读数/使用条件没有判据」这两个空洞：补条目之前实测全套判据仍绿。
    //   M3：now_key 的读数 guard → 恒真（同长度、行数不变）⇒ 第 10 条整块消失，期望首红且只红它。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one =
            run_ledger_mutation(dir, "if (inst.feature_fail_key_valid)", "if (true)", fails, err);
        if (!err.empty())
            std::printf("  [A-4-M3] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-4-M3] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-4", "expected=1 actual=0",
                   "CreateFeatureInputKey now_key;", "A-4-M3 now_key 读数 guard → 恒真");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-4-M3] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }
    //   M4：`if (retry_eligible)` → `if (!retry_eligible)`（判据调用被用上的那一行原先无条目）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one =
            run_ledger_mutation(dir, "if (retry_eligible)", "if (!retry_eligible)", fails, err);
        if (!err.empty())
            std::printf("  [A-4-M4] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-4-M4] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-4", "expected=1 actual=0",
                   "const bool retry_eligible =", "A-4-M4 if (retry_eligible) 取反");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-4-M4] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }
    //   M5：构造实参 `cdesc.Format` → `inst.color_fmt`（同类型、行数不变）⇒ 同一整块红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir, "now_key = make_feature_input_key(inst, cdesc.Format);",
            "now_key = make_feature_input_key(inst, inst.color_fmt);", fails, err);
        if (!err.empty())
            std::printf("  [A-4-M5] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-4-M5] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-4", "expected=1 actual=0",
                   "CreateFeatureInputKey now_key;", "A-4-M5 构造实参 cdesc.Format → inst.color_fmt");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-4-M5] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-5-M1：同 key 判据挪到门控之后。实测红 2 条 = 22 行表里 ck=0 ∧ kv=1 ∧ ke=1 的那两行
    //   （第 11 行与第 15 行；表里没有别的「门控关但 key 没变」的行），第一条红行是第 11 行。
    //   ★ 定向 D5（ck 翻转）期望本来就是 Rebuild ⇒ 不红，别把它算成「变异没被抓到」。
    {
        std::vector<std::string> fails;
        const int cases = compare_reuse_matrix(instance_reuse_mut_gate_first, false, fails);
        std::printf("  [A-5-M1] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=action", "expected=SameKey actual=Rebuild",
                   "input={cross_key_enabled=false, key_valid=true, key_equal=true",
                   "A-5-M1 同 key 判据挪到门控之后");
    }
    // A-5-M2：资源校验 || → &&。第一条红行是定向 D2（feature 缺失、池完整）。
    {
        std::vector<std::string> fails;
        const int cases = compare_reuse_matrix(instance_reuse_mut_and_resources, false, fails);
        std::printf("  [A-5-M2] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=action", "expected=CrossReuseSkipResources actual=CrossReuse",
                   "input={cross_key_enabled=true, key_valid=true, key_equal=false, geom_class=0, "
                   "feature=false, pool=0",
                   "A-5-M2 资源校验 || → &&");
    }

    // A-6-M1：删掉 OM 绑定分支。第一条红行是颜色组 i=7 格；第二条来自输出组（同一 3-bool 域的重放）。
    {
        std::vector<std::string> fails;
        const int cases = compare_zc_matrix(ngx_decide::zc_gate_config, ngx_decide::zc_gate_pointers,
                                            zc_decide_dir_mut_no_om, false, fails);
        std::printf("  [A-6-M1] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=dir", "expected=om_bound actual=ok",
                   "input={site=color, device_ok=true, desc_ok=true, in_om_set=true}",
                   "A-6-M1 删掉 in_om_set 分支");
    }
    // A-6-M2：③ 判在 ② 前面。第一条红行是闸门 i=12（req=1 ∧ sticky=1 ∧ backend=0）。
    {
        std::vector<std::string> fails;
        const int cases =
            compare_zc_matrix(zc_gate_config_mut_sticky_after_backend, ngx_decide::zc_gate_pointers,
                              ngx_decide::zc_decide_dir, false, fails);
        std::printf("  [A-6-M2] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=config", "expected=off actual=not_ngx",
                   "input={zc_requested=true, zc_sticky_disabled=true, backend_is_ngx=false, "
                   "passthrough=false",
                   "A-6-M2 ③ 判在 ② 前面");
    }

    // A-5-M3（2026-11-30 审核）：⑧ 六字段采集整块 —— 把 key_valid / key_equal 的**取值来源**互换（同长度、行数不变）。
    //   纯层矩阵按字段名构造 facts，永远看不见壳侧接反；⑧ 的整块子串因此消失 ⇒ 红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "        .key_valid         = g_inst.key_valid,\n"
            "        .key_equal         = g_inst.key == key,",
            "        .key_valid         = g_inst.key == key,\n"
            "        .key_equal         = g_inst.key_valid,", fails, err);
        if (!err.empty())
            std::printf("  [A-5-M3] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M3] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "const ngx_decide::ReuseFacts reuse_facts = {",
                   "A-5-M3 纯层矩阵按字段名构造 facts，永远看不见壳侧接反；⑧ 的整块子串因此消失 ⇒ 红。");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M3] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-5-M4（2026-11-30 审核）：⑩ 分派整块 —— 两个 case 标签互换（CrossReuse ↔ CrossReuseSkipResources，动作体不动）。
    //   分派标签↔动作的对应关系原先只靠动作片段间接覆盖，互换后全套仍绿。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    case ngx_decide::ReuseAction::CrossReuseSkipResources:\n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        log_ngx_error_throttled<log_throttle_slot::Slot::InstReuseSkip>(\n"
            "            L\"ngx_inst reuse skip reason=resources_invalid feature=%d pool=%d \"\n"
            "            L\"from=0x%llX to=0x%llX\",\n"
            "            feature_ok ? 1 : 0, pool_ok ? 1 : 0,\n"
            "            static_cast<unsigned long long>(g_inst.key),\n"
            "            static_cast<unsigned long long>(key));\n"
            "        break;\n"
            "\n"
            "    case ngx_decide::ReuseAction::CrossReuse:",
            "    case ngx_decide::ReuseAction::CrossReuse:\n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        \n"
            "        log_ngx_error_throttled<log_throttle_slot::Slot::InstReuseSkip>(\n"
            "            L\"ngx_inst reuse skip reason=resources_invalid feature=%d pool=%d \"\n"
            "            L\"from=0x%llX to=0x%llX\",\n"
            "            feature_ok ? 1 : 0, pool_ok ? 1 : 0,\n"
            "            static_cast<unsigned long long>(g_inst.key),\n"
            "            static_cast<unsigned long long>(key));\n"
            "        break;\n"
            "\n"
            "    case ngx_decide::ReuseAction::CrossReuseSkipResources:", fails, err);
        if (!err.empty())
            std::printf("  [A-5-M4] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M4] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "case ngx_decide::ReuseAction::SameKey:",
                   "A-5-M4 分派标签↔动作的对应关系原先只靠动作片段间接覆盖，互换后全套仍绿。");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M4] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-5-M5（2026-11-30 审核）：⑨ 定义整块 —— cross_key_reuse() 恒返回 false（配置开关静默失效；同长度、行数不变）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    return g_cross_key_reuse.load(std::memory_order_relaxed);",
            "    return false;", fails, err);
        if (!err.empty())
            std::printf("  [A-5-M5] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M5] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "bool cross_key_reuse()",
                   "A-5-M5 ⑨ 定义整块 —— cross_key_reuse() 恒返回 false（配置开关静默失效；同长度、行数不变）。");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M5] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }
    // A-5-M6（2026-11-30 审核）：重建尾部的 g_prev_key 回写 —— 同长度改成 = 0（行数不变）。
    //   ⑩ 钉的是 switch 内的 CrossReuse 分支；重建尾部这一行在 switch 之后，原先无任何条目覆盖。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    g_prev_key = key;",
            "    g_prev_key = 0;", fails, err);
        if (!err.empty())
            std::printf("  [A-5-M6] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M6] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "log_ngx_inst_switch(g_prev_key, key, dt);",
                   "A-5-M6 重建尾部 g_prev_key 回写同长度改成 = 0");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M6] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-5-M7：删掉 feature_create_failed 锁存保持分支（退回旧行为）。第一条红行是定向 D7。
    {
        std::vector<std::string> fails;
        const int cases = compare_reuse_matrix(instance_reuse_mut_no_fail_latch, false, fails);
        std::printf("  [A-5-M7] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=action", "expected=CrossReuseKeepFailLatch actual=CrossReuseSkipResources",
                   "feature_create_failed=true",
                   "A-5-M7 删掉 feature_create_failed 锁存保持分支");
    }

    // A-5-M8：把 !feature_ok && feature_create_failed 判在 !pool_ok 之前。第一条红行是定向 D8。
    {
        std::vector<std::string> fails;
        const int cases = compare_reuse_matrix(instance_reuse_mut_latch_before_pool, false, fails);
        std::printf("  [A-5-M8] cases=%d 失败=%zu\n", cases, fails.size());
        expect_red(fails, "field=action", "expected=CrossReuseSkipResources actual=CrossReuseKeepFailLatch",
                   "pool=1, feature_create_failed=true",
                   "A-5-M8 把 feature_create_failed 判在 !pool_ok 之前");
    }

    // A-5-M9（账本变异）：把 CrossReuseKeepFailLatch 的 return true; 改成 break;（锁存分支意外落入重建）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    case ngx_decide::ReuseAction::CrossReuseKeepFailLatch:\n"
            "        \n"
            "        \n"
            "        \n"
            "        g_inst.key   = key;\n"
            "        g_inst.first = true;\n"
            "        g_prev_key   = key;\n"
            "        return true;",
            "    case ngx_decide::ReuseAction::CrossReuseKeepFailLatch:\n"
            "        \n"
            "        \n"
            "        \n"
            "        g_inst.key   = key;\n"
            "        g_inst.first = true;\n"
            "        g_prev_key   = key;\n"
            "        break;",
            fails, err);
        if (!err.empty())
            std::printf("  [A-5-M9] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M9] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "case ngx_decide::ReuseAction::SameKey:",
                   "A-5-M9 CrossReuseKeepFailLatch 的 return true 改成 break");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M9] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-5-M10（2026-12-20 账本变异）：同 key 顶层快路径漏掉 key_valid（未初始化实例上的合法 key == 0 会被误判命中）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    if (g_inst.key_valid && g_inst.key == key)\n"
            "        return true;",
            "    if (g_inst.key == key)\n"
            "        return true;", fails, err);
        if (!err.empty())
            std::printf("  [A-5-M10] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M10] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "if (g_inst.key_valid && g_inst.key == key)",
                   "A-5-M10 同 key 快路径漏掉 key_valid");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M10] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-5-M11（2026-12-20 账本变异）：pool_ok 的 reactive 条件 || 改成 &&（开启 reactive 时不再约束 g_inst.reactive 非空）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "(!g_use_reactive || g_inst.reactive)",
            "(!g_use_reactive && g_inst.reactive)", fails, err);
        if (!err.empty())
            std::printf("  [A-5-M11] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-5-M11] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-5", "expected=1 actual=0",
                   "(!g_use_reactive || g_inst.reactive)",
                   "A-5-M11 pool_ok reactive 条件 || 改成 &&");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-5-M11] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M3（2026-11-30 审核，2026-12-06 M-6 升级）：指定初始化器字段错配 —— 互换 zc_req 与 zc_sticky。
    //   纯层矩阵按字段名构造 facts，壳侧接反后矩阵永远看不见；指定初始化器条目整块因此消失 ⇒ 红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(dir,
            "        .zc_requested       = zc_req,\n"
            "        .zc_sticky_disabled = zc_sticky,",
            "        .zc_requested       = zc_sticky,\n"
            "        .zc_sticky_disabled = zc_req,", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M3] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M3] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "        .zc_requested       = zc_req,", "A-6-M3 指定初始化器字段取值互换");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M3] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M4（2026-11-30 审核）：zc_decide_dir 前两个实参互换（color_dev ↔ desc_ok_in）。
    //   纯层矩阵按参数顺序构造调用，壳侧接反看不见；整行条目因此消失 ⇒ 红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "ngx_decide::zc_decide_dir(color_dev, desc_ok_in, om_in)",
            "ngx_decide::zc_decide_dir(desc_ok_in, color_dev, om_in)", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M4] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M4] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "zc_decide_dir(color_dev, desc_ok_in, om_in)", "A-6-M4 前两个实参互换");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M4] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M5（2026-11-30 审核）：两行 zc_same_device 上移到第一级配置闸门之前。
    //   真做「移动」而不是删除：删除也能让位置块红，但那不是审核实测的那条变异。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_move_mutation(
            dir,
            "    const bool color_dev = zc_same_device(in.color);\n"
            "    const bool out_dev   = !inst.downsample_needed && zc_same_device(in.output_target);",
            "    const ngx_decide::ZcConfigGate cfg_gate = ngx_decide::zc_gate_config(cfg_facts);",
            fails, err);
        if (!err.empty())
            std::printf("  [A-6-M5] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M5] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "const ngx_decide::ZcPointerFacts ptr_facts {", "A-6-M5 设备两行上移到配置闸门之前");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M5] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M6（2026-11-30 审核）：三个纯指针 fact 下移到指针闸门求值之后（null_tex 分支前）。
    //   同样做「移动」：事实采集块的相对位置是硬约束（zc_same_device 解引用纹理指针）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_move_mutation(
            dir,
            "    const ngx_decide::ZcPointerFacts ptr_facts {\n"
            "        .color_null  = (in.color == nullptr),\n"
            "        .output_null = (in.output_target == nullptr),\n"
            "        .same_tex    = (static_cast<const void *>(in.color) == "
            "static_cast<const void *>(in.output_target)),\n"
            "    };",
            "    if (ptr_gate == ngx_decide::ZcPointerGate::null_tex)", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M6] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M6] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "const ngx_decide::ZcPointerFacts ptr_facts {", "A-6-M6 指针 fact 下移到指针闸门求值之后");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M6] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M7（2026-12-05，OPEN-ISSUES 原 §40；2026-12-20 优化 A/B 更新）：颜色方向零拷贝守卫取反
    //   （`!inst.zc_in_ok` → `inst.zc_in_ok`）。行数不变、行为反过来（zc 帧才拷、非 zc 帧不拷）；
    //   §40 记的正是「这条判据补之前全绿」。
    //   诊断分支现为组合条件 `if (!inst.zc_in_ok && !pq_decoded_in_merged)`，整块锚点仍按 Release
    //   分支整段钉住（防止改块内任一行仍全绿）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    if (!inst.zc_in_ok)\n    {\n        if (inst.pq_linear_active)\n        {\n"
            "            if (!pq_decoded_in_merged)\n"
            "                pq_decode_ok = decode_pq_color_d11(ctx, in.color, c.cdesc, inst);\n        }\n"
            "        else\n            ctx->CopyResource(inst.color.Get(), in.color);\n    }",
            "    if (inst.zc_in_ok)\n    {\n        if (inst.pq_linear_active)\n        {\n"
            "            if (!pq_decoded_in_merged)\n"
            "                pq_decode_ok = decode_pq_color_d11(ctx, in.color, c.cdesc, inst);\n        }\n"
            "        else\n            ctx->CopyResource(inst.color.Get(), in.color);\n    }", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M7] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M7] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "    if (!inst.zc_in_ok)", "A-6-M7 颜色方向零拷贝守卫取反");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M7] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M8（2026-12-05，OPEN-ISSUES 原 §40）：输出方向 OM 解绑守卫恒真化（`if (inst.zc_out_ok)` → `if (true)`）。
    //   行数不变、每帧都做一次 OM 解绑；§40 记的另一半。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    if (inst.zc_out_ok)\n        om_guard.save_and_unbind(ctx);",
            "    if (true)\n        om_guard.save_and_unbind(ctx);", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M8] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M8] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "    if (inst.zc_out_ok)", "A-6-M8 输出方向零拷贝守卫恒真化");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M8] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M9（2026-12-05，计划审核实测发现的第三处）：`if (!inst.zc_out_ok)` 取反。
    //   取反后 zc 帧反而拷回、非 zc 帧不拷 —— 正是 `:6704-6707` 注释说的「用上一帧旧图覆盖 NGX 结果」。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    if (!inst.zc_out_ok)\n    {",
            "    if (inst.zc_out_ok)\n    {", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M9] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M9] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "    if (!inst.zc_out_ok)", "A-6-M9 输出方向回写守卫取反");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M9] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M10（2026-12-05）：`CopyResource(dst, src)` 两个实参互换。行数不变，
    //   效果是把池纹理拷进游戏后缓冲（方向反了），而 NGX 那帧的结果被丢弃。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "ctx->CopyResource(in.output_target, inst.output.Get());",
            "ctx->CopyResource(inst.output.Get(), in.output_target);", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M10] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M10] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "ctx->CopyResource(in.output_target, inst.output.Get());",
                   "A-6-M10 输出方向回写实参互换");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M10] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M11（2026-12-05）：把输出方向回写的 CopyResource **整行挪出守卫块** —— 行数不变，
    //   只把行首缩进从 12 空格改成 4 空格（即落到 `if` 的同级）。守卫不再守着它，
    //   于是零拷贝生效时这条 51.4 µs 的回写照旧执行、用上一帧的旧图覆盖 NGX 刚写好的结果。
    //   账本那条语句的子串以空白开头 ⇒ 强制行首锚定 ⇒ 缩进一变即视同该文本不存在 ⇒ 红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "            ctx->CopyResource(in.output_target, inst.output.Get());",
            "    ctx->CopyResource(in.output_target, inst.output.Get());", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M11] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M11] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "ctx->CopyResource(in.output_target, inst.output.Get());",
                   "A-6-M11 回写语句移出守卫块");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M11] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M12（2026-12-05）：把 `++inst.eval_fail_total;` **移出** `if (rr != Success)` 守卫块 ——
    //   行数不变，只把行首缩进 8 空格改 4 空格。移出去之后它在**设备丢失**的分支里也会自增，
    //   `log_gate_fail8_every256` 那条取证行的样本口径就被污染了。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "        ++inst.eval_fail_total;",
            "    ++inst.eval_fail_total;", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M12] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M12] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "++inst.eval_fail_total;",
                   "A-6-M12 失败计数自增移出守卫块");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M12] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M13（2026-12-05）：把 `++inst.eval_fail_streak;` **移出**它嵌套的那个
    //   `if (!device_removed && !zc_frame)` —— 行数不变，只把行首缩进 12 空格改 8 空格。
    //   移出去之后设备丢失帧与零拷贝帧的 eval 失败也会累加 streak，§3.9.7「3 次后回落原生
    //   上采样」的判据口径就被污染（那两类失败明确**不累加** streak）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "            ++inst.eval_fail_streak;",
            "        ++inst.eval_fail_streak;", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M13] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M13] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "++inst.eval_fail_streak;",
                   "A-6-M13 失败 streak 自增移出嵌套 if");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M13] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M14（2026-12-19）：PQ 编码失败门控被恒假化（跳过 Stop，失败帧被当作正常返回 true）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    if (!pq_encode_ok)\n        return StepResult::Stop;",
            "    if (false)\n        return StepResult::Stop;", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M14] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M14] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "pq_encode_ok",
                   "A-6-M14 PQ 编码失败 Stop 守卫恒假化");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M14] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M15（2026-12-19）：pq_changed 去掉 S-81 锁存门控（!inst.feature_create_failed）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    const bool pq_changed = !inst.feature_create_failed && (want_pq != inst.pq_linear_active);",
            "    const bool pq_changed = (want_pq != inst.pq_linear_active);", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M15] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M15] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "pq_changed",
                   "A-6-M15 pq_changed 绕过 S-81 feature_create_failed 门控");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M15] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M16（2026-12-19）：PQ 链生效时输出方向零拷贝旁路被改成 true（会直喂 R10G10B10A2）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    if (inst.pq_linear_active)\n    {\n"
            "        inst.zc_in_ok      = false;\n"
            "        inst.zc_out_ok     = false;\n"
            "        inst.zc_reason_in  = L\"pq_chain\";\n"
            "        inst.zc_reason_out = L\"pq_chain\";\n    }",
            "    if (inst.pq_linear_active)\n    {\n"
            "        inst.zc_in_ok      = false;\n"
            "        inst.zc_out_ok     = true;\n"
            "        inst.zc_reason_in  = L\"pq_chain\";\n"
            "        inst.zc_reason_out = L\"pq_chain\";\n    }", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M16] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M16] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "pq_chain",
                   "A-6-M16 PQ 链输出零拷贝旁路失效");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M16] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M17（2026-12-19）：超采样下采样生效时输出方向零拷贝旁路被改成 true（会绕过 Lanczos2 下采样）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "        if (inst.downsample_needed)\n        {\n"
            "            inst.zc_out_ok     = false;\n"
            "            inst.zc_reason_out = L\"downsample\";\n        }",
            "        if (inst.downsample_needed)\n        {\n"
            "            inst.zc_out_ok     = true;\n"
            "            inst.zc_reason_out = L\"downsample\";\n        }", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M17] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M17] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "downsample",
                   "A-6-M17 超采样下采样输出零拷贝旁路失效");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M17] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M18（2026-12-19）：dispatch_step_eval 输出后处理守卫漏掉 inst.downsample_needed（SDR 超采样会跳过下采样）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "        if (inst.pq_linear_active || inst.downsample_needed)\n"
            "            pq_encode_ok = finalize_output_d11(ctx, in.output_target, odesc, inst);",
            "        if (inst.pq_linear_active)\n"
            "            pq_encode_ok = finalize_output_d11(ctx, in.output_target, odesc, inst);", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M18] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M18] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "finalize_output_d11",
                   "A-6-M18 输出后处理守卫漏掉 downsample_needed");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M18] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M19（2026-12-20）：合并 PQ 解码生效后仍执行独立 decode_pq_color_d11（`if (!pq_decoded_in_merged)` → `if (false)`）。
    //   锚点带 12 空格缩进且全文件唯一（诊断分支为组合条件、辅助函数内用 decoded_in_merged 局部名）。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "            if (!pq_decoded_in_merged)",
            "            if (false)", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M19] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M19] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "if (!pq_decoded_in_merged)", "A-6-M19 合并 PQ 解码后仍重复独立解码");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M19] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M20（2026-12-20）：未请求零拷贝外层短路恒假化（`else if (!zero_copy_requested())` → `else if (false)`）。
    //   账本整块钉住 PQ → 未请求短路 → else 调 zc_evaluate 的位置与文本；短路条件一旦改写，该条目失配必红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    else if (!zero_copy_requested())",
            "    else if (false)", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M20] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M20] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "!zero_copy_requested()", "A-6-M20 未请求零拷贝外层短路失效");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M20] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    // A-6-M21（2026-12-20）：zc_evaluate 输出侧 downsample_needed 短路被删（去掉 `!inst.downsample_needed &&`）。
    //   输出侧 zc_same_device 重新无条件求值；账本「指针 fact + 指针闸门 + 设备两行」整块含新 out_dev 行，失配必红。
    {
        std::vector<std::string> fails;
        std::string err;
        const bool only_one = run_ledger_mutation(
            dir,
            "    const bool out_dev   = !inst.downsample_needed && zc_same_device(in.output_target);",
            "    const bool out_dev   = zc_same_device(in.output_target);", fails, err);
        if (!err.empty())
            std::printf("  [A-6-M21] 变异载入失败：%s\n", err.c_str());
        std::printf("  [A-6-M21] 账本失败=%zu（期望恰好 1 条）\n", fails.size());
        expect_red(fails, "cand=A-6", "expected=1 actual=0",
                   "const ngx_decide::ZcPointerFacts ptr_facts {",
                   "A-6-M21 输出侧 downsample_needed 短路失效");
        if (!only_one && !fails.empty())
        {
            ++failures;
            std::printf("  FAIL [A-6-M21] 只红这一条：实测 %zu 条\n", fails.size());
        }
    }

    std::printf("=== selfcheck: %d checks, %d failures ===\n", checks, failures);
    if (failures == 0)
        std::printf("ALL PASS\n");
    return failures == 0;
}

// ===========================================================================
// L1 副作用账本（计划 §C-4 的 E-2 / E-3 段）
//
// 记账单位是「**逐路径终值**」，不是「语句条数」：实现者正当合并同值写（4 处 g_hdr 写合成 1 处）时，
//   次数会变少 ⇒ 账本必须登记合并后的真实次数，并把合并事实写进 old_span（本批未合并，故 4 处全记）。
//   反过来，把 exchange 换成 store 会让日志从 1 条变 2 条、计数只少不多 ⇒ 只有「恰好等于」才抓得住
//   （「≥」反而更绿）。
// ===========================================================================
struct SideEffectEntry
{
    const char *cand;     // 候选 id（如 A-1）
    const char *old_span; // 旧代码行段（符号锚点 + 基线行号；行号会腐烂，故必须同时给符号）
    const char *stmt;     // 有副作用语句的可识别子串（全局写 / 实例字段写 / 日志调用 / atomic 的文本形态）
    int count;            // 出现次数：必须**恰好等于**（不是 ≥）
    const char *criteria; // 判据 ID：只许白名单内的真实值（见下方 kCriteriaWhitelist：E-2 / E-3）
};

// stmt 的两种写法，钉住的东西**不一样**（独立审核实测出差异，别混为一谈）：
//   ① 以空白开头（如 12 空格 + 三行整块）：钉住「行首缩进 + 语句」。子串本身是行内起点，所以匹配起点
//      能在这一行的缩进空白里后移 —— 12 空格前缀在 16 空格缩进下，后 12 个空格 + 语句依然命中，
//      count 不变 ⇒ 块首行缩进 +1 / +4 / +8 全绿。故 evaluate_side_effects 对这类子串**强制行首锚定**
//      （见 stmt_blank_kind / count_stmt），缩进改了就视同该段文本不存在。
//   ② 以实字符开头（如 zc_texture_ok( ）：只钉**语句文本本身**（多行子串另钉它自己内部的换行与
//      续行缩进），**不**钉该语句在自己那一行的起始列 —— 这类子串含不到行首缩进，别把①的强度写到它头上。
//      注意 ①②的分界是**首字节**，不是「有没有多行」：多行子串若首字节是实字符（如
//      const bool depth_inv = … 开头的三行块），仍属② —— 只钉文本与块内换行，块首行的缩进照样不钉。

// criteria 选 E-2（不是 E-3）：这两条钉的是「留在调用点的语句集合不变」（读数没被搬进纯层），
//   而不是「全局终值不变」；终值是 E-3 的推理结论，语句集合不变是它的前提。
// ★ A-1 是本账本的第一批真实条目。只登记**留在调用点**的副作用语句（纯层零副作用由 L2 证明）；
//   次数全部先实测再登记，不许猜 —— 现存 A-1 两条（判据整块、来源串产出点）
//   都是先实测各恰好 1 次再登记的。
//   2026-12-01（NgxHdr 两态化）：原 9 条收缩为 3 条 —— forced-on / forced-off 两块、两处 `*src=`、
//   cached 闸门、dc 三行、sw_state echo 全部随 auto 四级链删除；剩下的是两态判据的整块与两处写。
//   ★ 登记次序必须是 ③→①（evaluate_side_effects 要求首次命中行号严格递增）：
//   ③ 整块的首行在 resolve_is_hdr 入口，早于 ① 的来源调用。
const std::vector<SideEffectEntry> kSideEffects = {
    {"A-1", "resolve_is_hdr（两态判据三行整块：invalid 取位 + hdr_value 判定 + 来源回填守卫；"
             "恒真化 / 删读 / 换序都会让整块消失）",
     "    const bool invalid = (g_config_warn & kWarnHdrModeInvalid) != 0;\n"
     "    const bool is_hdr = ngx_decide::hdr_value(g_hdr_mode);\n"
     "    if (src)",
     1, "E-2"},
    {"A-1", "resolve_is_hdr（来源串唯一产出点：纯层 hdr_source_name；改成壳侧字面量会让本行消失）",
     "*src = ngx_decide::hdr_source_name(", 1, "E-2"},
    // ★★ A-3 的三条不是「映射」的账本（映射零副作用，编 count=0 就是恒真空断言），而是本批**真正的**
    //   硬边界：两个 ini 缓存 accessor 的**读数必须留在调用点**（计划文档 §A-3 第 266-268 行「不改读次数」）。
    //   没有它们时，这条边界只能靠人剥注释数 —— 审核实测：L2 只扫 NgxDecisions.h、2a 的 T-0…T-12
    //   不数 accessor ⇒ 整条硬边界零机械判据（把 accessor 并进纯层，全套判据仍全绿）。
    //   为什么**按站点**登记、而不是按 accessor 汇总成 count=3：
    //     ① 三个站点里有两处用的是同一组临时量行（`const bool depth_inv = ...`），单行片段无法区分站点；
    //     ② count=3 的汇总会放过「一处少读一次、另一处多读一次」的抵消（净数不变 ⇒ 绿）。
    //   每条整块同时钉住三件事：读了（accessor 调用）、读进哪（临时量 / cf 字段）、读给谁（纯层调用的实参 /
    //   map_create_flags 的输入），任何一处被搬进纯层 / 被 `ev.is_hdr` 之类替换掉、或两读顺序互换，
    //   子串就不再存在 ⇒ 红。
    //   ★ 第三条（cf 段）是 2026-11-30 审计补的：前两条只覆盖 3 个读取站点中的 2 个 —— 把「删读 / 换序 /
    //     条件读」施加在 cf 段时全套判据仍绿（实测：depth 计数 3→2 / mv 计数 3→2 / 两读换序 / 条件读，
    //     `--ledger` 与 `--all` 均 EXIT=0）。该段是 map_create_flags 的输入读取（与 A-3 位图映射同批留在
    //     壳侧），整块钉住后三条合计才真正等于全文件的各 3 次（三站点各 1 次，逐站点由条目钉住）；
    //     登记次序按首次命中行号升序（2992 < 3059 < 3069），故本条插在 ev.bits 条之前。
    {"A-3", "flags_input_bits @ a8274c8:2994-2995（两条 if 各读一次；本批改为两个临时量后传参）",
     "const bool depth_inv = ffx12::depth_inverted();\n    const bool mv_jit = "
     "ffx12::motion_vectors_jittered();\n    return ngx_decide::flags_input_bits(is_hdr, depth_inv, mv_jit);",
     1, "E-2"},
    {"A-3", "build_create_flags @ a8274c8:3061-3062（第三站点：cf 两读是 map_create_flags 的输入，"
              "与 A-3 位图映射同批留在壳侧；整块钉住 ⇒ 删读 / 换序 / 条件读三类改动必红）",
     "cf.depth_inverted = ffx12::depth_inverted();\n    cf.mv_jittered    = "
     "ffx12::motion_vectors_jittered();",
      1, "E-2"},
    {"A-3", "build_create_flags @ a8274c8:3069-3070（ev.bits 两读；cf 两读见上一条，基线 :3061-3062）",
     "const bool depth_inv = ffx12::depth_inverted();\n    const bool mv_jit = "
     "ffx12::motion_vectors_jittered();\n    ev.bits = ngx_decide::flags_input_bits(ev.is_hdr, depth_inv, mv_jit);",
     1, "E-2"},
    // ★★ A-6 的十五条：本批搬的是**判定树**，8 个宽串、17 行 inst.zc_reason_* 赋值与三个 D3D 函数的
    //   调用/采集成序全部留壳。十四条各钉一件事：
    //   ①②③ 三个 D3D 判定函数的**定义 + 调用点计数**（3/3/2）：纯层只收 bool，不提前把返回值算好当实参
    //      （仅输出侧 downsample_needed 时短路跳过 zc_same_device 与 zc_texture_ok）—— 计数立刻变（R-6 的机械判据）。
    //   ④ 复位四行整块 × 2 站点（zc_evaluate 与池重建观察缓存；两处文本逐字节相同，故 count=2 同时
    //      钉住）。B3/B4 没有同款条目 —— 本批把「复位必须先于纯层调用」变成显式账本项。
    //   ⑤ 四个廉价读各恰好一次：纯层不读任何 g_*（L2 已证明），这里钉**壳侧仍读且各只读一次**。
    //   ⑥ 纯函数调用点 × 2（计划 §A-6「最终形态：调两次」）：没有它时「纯层写好了、壳还在用旧 if 链」
    //      或「第二次调用被顺手删掉（后三个 fact 永远 false ⇒ null/same_tex 判据变死代码）」全绿。
    //   ⑦ 三个纯指针 fact 整块：同一资源当 SRV+UAV 的早退在壳侧采集，纯层矩阵看不到采集表达式。
    //   ⑧ 颜色方向 && 短路块 + zc_texture_ok 的**指针实参** &inst.zc_reason_in：多调一次/提前求值/
    //      实参写错文件都会让这块子串消失。
    //   ⑨ OM 查询整行：全文件唯一调用点；改成无条件调用会让「设备不一致 / desc 失败」的路径也多一次
    //      D3D 查询（热路径）。
    //   ⑩ 输出方向 && 短路块 + zc_decide_dir 第三个实参**字面量 false** —— 「壳侧恒传 false」夹具测不到
    //      （计划 §C-3.6 的 R-T 段：属 E0 / 代码审核），这一条是它唯一的机械锚点。
    //   ⑪–⑭（2026-11-30 B-8c）：指定初始化器前四字段 / 占位 false 首行 / zc_decide_dir 实参顺序 /
    //      颜色方向分派整块 —— 纯层矩阵按字段名与参数顺序构造，壳侧接反、换序、改占位值都看不见。
    // 登记次序 = 剥注释文本里的首次命中行号升序（实测 3780 < 3826 < 3839 < 3879 < 3887 < 3895 <
    //   3899 < 3903 < 3922 < 3947 < 3950 < 3951 < 3954 < 3973），L1 的「相对顺序不倒退」按此判。
    {"A-6", "zc_texture_ok 定义 + zc_evaluate 两方向调用 @ 1f3c563:3779-3819 / :3921-3922、:3945-3946"
     "（定义 1 + 调用 2；本批只搬判据，调用与指针实参全部留壳）",
     "zc_texture_ok(", 3, "E-2"},
    {"A-6", "zc_same_device 定义 + zc_evaluate 两处调用 @ 1f3c563:3825-3833 / :3916-3917（定义 1 + 调用 2）",
     "zc_same_device(", 3, "E-2"},
    {"A-6", "zc_color_in_om_set 定义 + zc_evaluate 唯一调用 @ 1f3c563:3838-3865 / :3925",
     "zc_color_in_om_set(", 2, "E-2"},
    {"A-6", "zc_evaluate 复位 @ 1f3c563:3874-3877 与池重建观察缓存复位 @ :4478-4481（同一块 4 行，两站点）",
     "    inst.zc_in_ok      = false;\n    inst.zc_out_ok     = false;\n"
     "    inst.zc_reason_in  = L\"off\";\n    inst.zc_reason_out = L\"off\";",
     2, "E-3"},
    {"A-6", "zc_evaluate 闸门读取 @ 1f3c563:3879/3884/3887/3894（四个廉价读各恰好一次；纯层不读 g_*）",
     "    const bool zc_req         = zero_copy_requested();\n"
     "    const bool zc_sticky      = g_zero_copy_disabled.load(std::memory_order_relaxed);\n"
     "    const bool backend_is_ngx = (ffx12::backend() == ffx12::BackendKind::Ngx);\n"
     "    const bool passthrough    = g_passthrough;",
     1, "E-2"},
    // ★ 2026-11-30（B-8c）+ 2026-12-06（M-6 拆分）：指定初始化器是「字段名 ↔ 取值来源」的唯一绑定文本。
    //   纯层矩阵按字段名构造 facts，壳侧把值接反时矩阵永远看不见。
    {"A-6", "zc_evaluate 指定初始化器 @ 135f9c2:3894-3898（四个配置字段名 ↔ 取值来源；值错配/换序即消失）",
     "        .zc_requested       = zc_req,\n"
     "        .zc_sticky_disabled = zc_sticky,\n"
     "        .backend_is_ngx     = backend_is_ngx,\n"
     "        .passthrough        = passthrough,",
     1, "E-2"},
    {"A-6", "zc_evaluate @ 1f3c563:3879-3898（配置闸门纯函数唯一调用点）",
     "ngx_decide::zc_gate_config(", 1, "E-2"},
    // ★ 2026-11-30（B-8c）+ 2026-12-06（M-6）：指针 fact 块 + 指针闸门 + null/same_tex 分支 + 设备两行整块。
    //   解引用两行必须出现在两次闸门之后，指针 fact 必须出现在指针闸门之前，任何一侧移动都会让整块子串消失。
    //   注意本条目必须排在下方 zc_gate_pointers( 之前（first[combined] < first[zc_gate_pointers]）。
    {"A-6", "zc_evaluate 指针 fact + 指针闸门 + 设备两行 @ 135f9c2:3922-3942"
             "（指针 fact 在指针闸门之前；zc_same_device 两行在两次闸门之后）",
     "    const ngx_decide::ZcPointerFacts ptr_facts {\n"
     "        .color_null  = (in.color == nullptr),\n"
     "        .output_null = (in.output_target == nullptr),\n"
     "        .same_tex    = (static_cast<const void *>(in.color) == "
     "static_cast<const void *>(in.output_target)),\n"
     "    };\n"
     "    const ngx_decide::ZcPointerGate ptr_gate = ngx_decide::zc_gate_pointers(ptr_facts);\n"
     "    if (ptr_gate == ngx_decide::ZcPointerGate::null_tex)\n"
     "    {\n"
     "        inst.zc_reason_in  = L\"null\";\n"
     "        inst.zc_reason_out = L\"null\";\n"
     "        return;\n"
     "    }\n"
     "    if (ptr_gate == ngx_decide::ZcPointerGate::same_tex)\n"
     "    {\n"
     "        inst.zc_reason_in  = L\"same_tex\";\n"
     "        inst.zc_reason_out = L\"same_tex\";\n"
     "        return;\n"
     "    }\n"
     "\n"
     "    \n"
     "    \n"
     "    const bool color_dev = zc_same_device(in.color);\n"
     "    const bool out_dev   = !inst.downsample_needed && zc_same_device(in.output_target);",
     1, "E-2"},
    {"A-6", "zc_evaluate @ 1f3c563:3901-3915（指针闸门纯函数唯一调用点）",
     "ngx_decide::zc_gate_pointers(", 1, "E-2"},
    {"A-6", "zc_evaluate 颜色方向 @ 1f3c563:3919-3922（&& 短路 + zc_texture_ok 的指针实参）",
     "    const bool desc_ok_in = color_dev &&\n        zc_texture_ok(cdesc, inst.rw, inst.rh, "
     "inst.color_fmt, D3D11_BIND_SHADER_RESOURCE,\n                      &inst.zc_reason_in);",
     1, "E-2"},
    {"A-6", "zc_evaluate 颜色方向 OM 查询 @ 1f3c563:3924（&& 短路，全文件唯一调用点）",
     "    const bool om_in = desc_ok_in && zc_color_in_om_set(ctx, in.color);", 1, "E-2"},
    // ★ 2026-11-30（B-8c）：6e 是实参顺序（纯层矩阵按参数顺序构造调用，壳侧接反看不见）；
    //   4a2/4b 是「条件标签 ↔ 块体 ↔ reason」的映射：把 om_bound/ok 两个标签互换、或在 desc_fail
    //   注释位补一个分支，原实现全套全绿（A-6 审计）。分派块从 om_bound 条件起、到 ok 块体后的
    //   desc_fail 注释行止：两个标签与两段块体同处一个子串，交换/插入都会让它消失。
    {"A-6", "zc_evaluate 颜色方向分派 @ 135f9c2:3951（zc_decide_dir 实参顺序 "
             "color_dev → desc_ok_in → om_in；6e 互换即消失）",
     "    const ngx_decide::ZcDir dir_in = ngx_decide::zc_decide_dir(color_dev, desc_ok_in, om_in);",
     1, "E-2"},
    {"A-6", "zc_evaluate 颜色方向分派 @ 135f9c2:3954-3969"
             "（om_bound/ok 两个条件标签 ↔ 块体 ↔ reason；desc_fail 注释行位置）",
     "    else if (dir_in == ngx_decide::ZcDir::om_bound)\n"
     "    {\n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        inst.zc_reason_in = L\"om_bound\";\n"
     "    }\n"
     "    else if (dir_in == ngx_decide::ZcDir::ok)\n"
     "    {\n"
     "        inst.zc_in_ok     = true;\n"
     "        inst.zc_reason_in = L\"ok\";\n"
     "    }\n"
     "    \n",
     1, "E-2"},
    {"A-6", "zc_evaluate 输出方向 @ 1f3c563:3944-3946 与输出判定 @ :3949（in_om_set 恒传 false）",
     "    const bool desc_ok_out = out_dev &&\n        zc_texture_ok(odesc, inst.dw, inst.dh, "
     "inst.output_fmt, D3D11_BIND_UNORDERED_ACCESS,\n                      &inst.zc_reason_out);\n"
     "    const ngx_decide::ZcDir dir_out = ngx_decide::zc_decide_dir(out_dev, desc_ok_out, false);",
     1, "E-2"},
    // ★★ A-4 的十二条：本批搬的是**判据**，动作一条都不搬（计划 §A-4 第 284-286 行）。
    //   A-3 那三条钉「读数不搬」，这九条钉「动作不搬 + 判据确实被调用 + 壳侧派生变量本身正确」：
    //   ①② 失败记录 = 4 个实例字段写 + key_fail 日志（按站点计 1 次；`record_feature_create_failure(`
    //      这个裸子串剥注释后实测 2 次 = 定义 1 + 调用 1，故拆成两条、不汇总成 2）；
    //   ③ 清锁重试 = feature_create_failed + 4 个 feature_fail_* 的清零；
    //   ④⑤ 两条日志标记（日志形状是实机取证入口，改一个字就是改取证口径）；
    //   ⑥⑦ 两个纯函数的**唯一**调用点 —— 没有这两条时「纯层函数写好、壳还在用旧判据」
    //      或「纯函数成了死代码」都全绿（判据存在 ≠ 判据被用上）。
    //   ⑧⑨ 2026-11-30 审核 MINOR-1 补的两条：key_equal 派生整块 / now_ms 整行；另把原 ⑦ 的
    //      「should_retry_create 单行调用」升级为**整块**（含第二行的 inst.feature_fail_tick）—— 三处都是「纯层矩阵
    //      永远看不见」的壳侧接线：审核实测变异（key_equal 插 `!` / now_ms 改裸调 / fail_tick 改
    //      `0ull` / key_fail 日志参数改 `? 0 : 0`）四个全绿 ⇒ 至少前三个必须变成判据。
    //      第 ④ 个（日志参数 `retry_eligible ? 1 : 0`）**不**入账：E-2 只要求「日志语句集合与顺序
    //      不变」，参数值映射不在 E-2 口径内（F10 也只断言格式串与顺序），登记它就越出可证明的段。
    //      ⇒ **已知边界，不是漏了**：日志参数值本批不可机械覆盖（E-2 只钉语句集合与顺序），
    //      靠人工把 old→new 逐字符对照一遍兜底。下一个人改到这里时，别以为账本绿了就等于参数值
    //      没被改坏 —— 审核实测 `? 1 : 0` 改成 `? 0 : 0` 全套判据照绿。
    // ★ 登记次序 = 各条在剥注释文本里的**首次命中行号升序**（L1 的「相对顺序不倒退」按此判）：
    //   record 字段块(4001) < key_fail 标记(4010) < is_retry_eligible_rc 调用(4251) <
    //   record 调用(4255) < key_equal 派生块 < now_ms 行 < should_retry_create 调用 < key_retry
    //   标记 < 清锁块。
    {"A-4", "record_feature_create_failure @ a8274c8:3997-4015（4 个实例字段写；动作不搬）",
     "inst.feature_fail_key       = key;\n    inst.feature_fail_key_valid = true;\n"
     "    inst.feature_fail_rc        = rc;\n    inst.feature_fail_tick      = GetTickCount64();",
     1, "E-2"},
    {"A-4", "key_fail 日志标记 @ a8274c8:3986",
     "L\"ngx_core create_feature key_fail rw=%u rh=%u dw=%u dh=%u pq=%d preset=%d \"", 1, "E-2"},
    // ★ 2026-12-05（OPEN-ISSUES §26）：这条守卫原先不在任何条目里 —— 把
    //   `if (rr != NVSDK_NGX_Result_Success)` 改成 `if (true)`，全套判据仍绿（实测）。
    //   本条把「守卫行 + `{` + 块首两条语句」四行整块钉住：改守卫 / 删守卫 /
    //   把块首语句移出块，任一改动都会让整块消失 ⇒ 红。
    //   已知代价：`count=1` 是「恰好等于」，将来若在别处再出现同样四行会误红 —— 与账本既有风格一致。
    {"A-4", "create_feature 失败分支守卫 @ 35e558c:4354-4357（守卫行 + { + 块首两条语句）",
     "    if (rr != NVSDK_NGX_Result_Success)\n"
     "    {\n"
     "        inst.feature = nullptr;\n"
     "        inst.feature_create_failed = true;", 1, "E-2"},
    {"A-4", "create_feature 失败分支 @ a8274c8:4248-4249（判据调用 + if 使用点；取反就红）",
     "const bool retry_eligible = ngx_decide::is_retry_eligible_rc(static_cast<unsigned int>(rr));\n"
     "        if (retry_eligible)",
     1, "E-2"},
    {"A-4", "create_feature 失败分支 @ a8274c8:4249-4254（唯一调用点；判据换纯层后仍须调它）",
     "record_feature_create_failure(\n                inst, make_feature_input_key_from(inst, flag_eval), "
     "static_cast<unsigned int>(rr),",
     1, "E-2"},
    // ★★ A-5 的**十二**条（插在 A-4 的 create_feature 条目与 dispatch 条目**之间** —— 账本的相对顺序按
    //   剥注释文本的首次命中行号判，而 ensure_instance 在文件里正落在 create_feature 之后、dispatch 之前）。
    //   本批搬的是**判据**，动作一条都不搬（计划 §A-5 的两条硬约束）。十二条各钉一件事：
    //   ① 六项尺寸/格式比较**整块**：本批唯一一条「纯层矩阵永远看不见」的判据（geom_equal 由壳算后传入）。
    //      漏一项 / 两边接反 / == 写成 != 三种变异都让整块子串消失 ⇒ 红（实测记录见提交信息）。
    //      没有这一条时，纯层全绿而壳侧可能比对的是两个错字段 —— §C-5「fact 采集未验证」的同型风险。
    //   ② feature 句柄 + 池纹理判空（默认关 reactive 时允许 reactive 为空）**整块**：同上，纯层只看到 feature_ok / pool_ok 两个 bool，
    //      壳侧某项条件写错/漏判，纯层矩阵一样全绿。
    //   ③ 纯函数的唯一调用点：没有它时「纯层函数写好、壳还在用旧 if 链」或「纯函数成了死代码」全绿。
    //   ④ 同 key 快速路径的动作块（只补一次 tick 后 return true）：R-3 要求同 key 判据不经过门控，
    //      这一块是它「命中后不动别的东西」的证据。
    //   ⑤ InstReuseSkip 日志**连模板实参**：模板实参是编译期状态（独立限频槽）。纯层 L2-2 只禁 log_ngx
    //      前缀，管不到模板实参 ⇒ 把槽换成 InstReuse 会让两个调用点共享计数器、后出现者的首现被吞。
    //   ⑥ 跨 key 复用路的**前两行**（reuse 日志 + key 回写）。单看 g_inst.key 会在别处也命中，所以整块。
    //   ⑦ 跨 key 复用路的**后两行**（first / g_prev_key）两行整块 —— 2026-11-30 审核
    //      N-1：⑥ 原先在描述里写了这 3 项、子串里却没有 ⇒ 把 first=true 改成 false、tick 改 0、prev_key
    //      改 0（同长度、行数不变）三种变异**普通跑与 --ledger 双双全绿**。而 first=true 正是 :4786-4790
    //      的 MINOR-1 结论：复用不补 Reset ⇒ 新 key 继承旧 key 的时域历史，是**画面层**问题、日志看不出来
    //      ⇒ 必须三行整块钉住（拆成三条会放过「一项写成别的但仍命中」的抵消）。
    //   ⑧ reuse_facts 六字段采集 + 紧跟的 switch **九行整块**（2026-11-30 审核）：六个 bool 的
    //      **来源**原先无任何条目 —— 字段互换（key_valid/key_equal、feature_ok/pool_ok）、置恒值、
    //      geom_equal 接线写 true、cross_key_reuse() 改成条件求值 / 双读，实测 20 条变异全绿。整块同时
    //      钉住「事实从哪来」「什么条件下读」「与 switch 相邻（不许在中间插 return 旁路分派）」。
    //   ⑨ cross_key_reuse 定义 **四行整块**：配置门控的读数本体；返回恒 true/false 会让 ini 开关静默失效。
    //   ⑩ instance_reuse 分派**整块**（switch 起到收尾 }）：case 标签↔动作对应、fallthrough/return
    //      语义原先无判据 —— 标签互换 / 删标签 / Rebuild 与 Skip 的 break 改 return true / CrossReuse
    //      结尾 return 改 break，六类变异全绿（动作行本身由 ④⑥⑦ 钉，分派结构没有）。
    {"A-5", "ensure_instance（同 key 顶层快速路径：早于 geom_equal / pool_ok / cross_key_reuse，必须带 key_valid）",
     "    if (g_inst.key_valid && g_inst.key == key)\n        return true;",
     1, "E-3"},
    {"A-5", "ensure_instance @ f880665:4738-4739（六项尺寸/格式比较整块；纯层矩阵看不见它）",
     "const bool geom_equal = g_inst.rw == rw && g_inst.rh == rh && g_inst.dw == dw && g_inst.dh == dh &&\n"
     "                            g_inst.color_fmt == color_fmt && g_inst.output_fmt == output_fmt;",
     1, "E-2"},
    {"A-5", "ensure_instance @ f880665:4747-4749（feature / 池纹理判空整块；默认关 reactive 时允许 reactive 按需懒建；纯层只看到两个 bool）",
     "const bool feature_ok = (g_inst.feature != nullptr);\n    const bool pool_ok    = (g_inst.color && "
     "g_inst.depth && g_inst.motion &&\n                             (!g_use_reactive || g_inst.reactive) && "
     "g_inst.output);",
     1, "E-2"},
    {"A-5", "ensure_instance @ 8835316:4785-4793（七个 fact 采集：字段来源 + cross_key_reuse 求值 + 与 switch 相邻；整块钉住）",
     "    const ngx_decide::ReuseFacts reuse_facts = {\n"
     "        .cross_key_enabled = cross_key_reuse(),\n"
     "        .key_valid         = g_inst.key_valid,\n"
     "        .key_equal         = g_inst.key == key,\n"
     "        .geom_equal        = geom_equal,\n"
     "        .feature_ok        = feature_ok,\n"
     "        .pool_ok           = pool_ok,\n"
     "        .feature_create_failed = g_inst.feature_create_failed,\n"
     "    };\n"
     "    switch (ngx_decide::instance_reuse(reuse_facts))",
     1, "E-3"},
    {"A-5", "ensure_instance @ f880665:4761（纯函数的唯一调用点；判据被用上的证据）",
     "switch (ngx_decide::instance_reuse(reuse_facts))", 1, "E-2"},
    {"A-5", "ensure_instance @ 8835316:4794-4830（instance_reuse 分派整块：case 标签↔动作 + fallthrough/return；switch 头行由 ③ 钉，动作不搬）",
     "    {\n"
     "    case ngx_decide::ReuseAction::SameKey:\n"
     "        return true;\n"
     "\n"
     "    case ngx_decide::ReuseAction::CrossReuseSkipResources:\n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        log_ngx_error_throttled<log_throttle_slot::Slot::InstReuseSkip>(\n"
     "            L\"ngx_inst reuse skip reason=resources_invalid feature=%d pool=%d \"\n"
     "            L\"from=0x%llX to=0x%llX\",\n"
     "            feature_ok ? 1 : 0, pool_ok ? 1 : 0,\n"
     "            static_cast<unsigned long long>(g_inst.key),\n"
     "            static_cast<unsigned long long>(key));\n"
     "        break;\n"
     "\n"
     "    case ngx_decide::ReuseAction::CrossReuse:\n"
     "        log_ngx_inst_reuse(g_inst.key, key);\n"
     "        g_inst.key            = key;\n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        \n"
     "        g_inst.first          = true;\n"
     "        g_prev_key            = key;\n"
     "        return true;\n"
     "\n"
     "    case ngx_decide::ReuseAction::CrossReuseKeepFailLatch:\n"
     "        \n"
     "        \n"
     "        \n"
     "        g_inst.key   = key;\n"
     "        g_inst.first = true;\n"
     "        g_prev_key   = key;\n"
     "        return true;\n"
     "\n"
     "    case ngx_decide::ReuseAction::Rebuild:\n"
     "        break;\n"
     "    }",
     1, "E-3"},
    {"A-5", "ensure_instance @ f880665:4763-4765（同 key 快速路径：直接 return；动作不搬）",
     "case ngx_decide::ReuseAction::SameKey:\n"
     "        return true;",
     1, "E-3"},
    {"A-5", "ensure_instance @ f880665:4775-4780（InstReuseSkip 限频槽 + 日志形状；动作不搬）",
     "log_ngx_error_throttled<log_throttle_slot::Slot::InstReuseSkip>(", 1, "E-2"},
    {"A-5", "ensure_instance @ f880665:4784-4785（跨 key 复用路前两行：reuse 日志 + key 回写）",
     "log_ngx_inst_reuse(g_inst.key, key);\n        g_inst.key            = key;", 1, "E-3"},
    {"A-5", "ensure_instance @ f880665:4791-4793（复用必须补 Reset：first / prev_key 两行整块）",
     "g_inst.first          = true;\n"
     "        g_prev_key            = key;",
     1, "E-3"},
    {"A-5", "ensure_instance @ 8835316:4840-4841（重建尾部的 g_prev_key 回写：漏了它会让下一帧的 switched 判定用旧 key；同长度改成 = 0 全套判据绿，本条目即为止洞）",
     "    log_ngx_inst_switch(g_prev_key, key, dt);\n    g_prev_key = key;",
     1, "E-3"},
    {"A-5", "cross_key_reuse 定义 @ 8835316:6041-6044（配置门控读数整块；恒 true/false 必红）",
     "bool cross_key_reuse()\n"
     "{\n"
     "    return g_cross_key_reuse.load(std::memory_order_relaxed);\n"
     "}",
     1, "E-2"},
    {"A-6", "dispatch_step_pool（pq_changed 含 S-81 feature_create_failed 门控 + 懒编译 dev 参数）",
     "    const bool want_pq = want_pq_linear_chain(g_device.Get(), cdesc.Format, odesc.Format);\n"
     "    \n"
     "    const bool pq_changed = !inst.feature_create_failed && (want_pq != inst.pq_linear_active);", 1, "E-2"},
    {"A-6", "dispatch_step_zerocopy（PQ 线性链与未请求零拷贝先于 zc_evaluate 短路）",
     "    if (inst.pq_linear_active)\n    {\n"
     "        inst.zc_in_ok      = false;\n"
     "        inst.zc_out_ok     = false;\n"
     "        inst.zc_reason_in  = L\"pq_chain\";\n"
     "        inst.zc_reason_out = L\"pq_chain\";\n    }\n"
     "    else if (!zero_copy_requested())\n    {\n"
     "        inst.zc_in_ok      = false;\n"
     "        inst.zc_out_ok     = false;\n"
     "        inst.zc_reason_in  = L\"off\";\n"
     "        inst.zc_reason_out = inst.downsample_needed ? L\"downsample\" : L\"off\";\n    }\n"
     "    else\n    {\n"
     "        zc_evaluate(in, ctx, cdesc, odesc, inst);", 1, "E-2"},
    {"A-6", "dispatch_step_zerocopy（超采样下采样旁路输出零拷贝）",
     "        if (inst.downsample_needed)\n        {\n"
     "            inst.zc_out_ok     = false;\n"
     "            inst.zc_reason_out = L\"downsample\";\n        }", 1, "E-2"},
    // ★ 2026-12-05（§26）：重试闸门守卫原先不在任何条目里 —— 改成 `if (true)` 全套仍绿（实测）。
    //   块首语句 `CreateFeatureInputKey now_key;` 在 8 行注释之后（剥注释后是 8 个空格的空白行），与守卫**不连续**，
    //   故本条只能钉到 `{`；该语句本身已由本数组的 dispatch 条目单独钉住（实字符开头、不钉行首缩进）。
    {"A-4", "dispatch 第 5 步后重试闸门守卫 @ 35e558c:6180-6181（守卫行 + {）",
     "    if (inst.feature_create_failed)\n    {", 1, "E-2"},
    // ★ A-4 第 10 条（2026-11-30 审核）：`now_key` 的**读数条件**原先无条目 —— 改成无条件读
    //   （`if (inst.feature_fail_key_valid)` → `if (true)`）后全套判据仍绿，与 A-1 的 displayconfig 同型。
    //   整块钉住 guard + 构造两行：删 guard / 取反 / 换读数来源都让整块消失 ⇒ 红。
    {"A-4", "dispatch 第 5 步后 @ 4c30041+5b:6606-6608（now_key 读数条件整块：guard + 构造；删掉 guard 就多读一次）",
     "CreateFeatureInputKey now_key;\n        if (inst.feature_fail_key_valid)\n"
     "            now_key = make_feature_input_key(inst, cdesc.Format);",
     1, "E-2"},
    {"A-4", "dispatch 第 5 步后 @ 4c30041+5b:6615-6616（key_equal 派生整块；插一个 ! 就红）",
     "const bool key_equal = inst.feature_fail_key_valid &&\n"
     "                               ngx_param_map::same_feature_input_key(now_key, inst.feature_fail_key);",
     1, "E-2"},
    {"A-4", "dispatch 第 5 步后 @ 4c30041+5b:6617（now_ms 整行；改裸调就红）",
     "const std::uint64_t now_ms = inst.feature_fail_key_valid ? GetTickCount64() : 0;", 1, "E-2"},
    {"A-4", "dispatch 第 5 步后 @ 4c30041+5b:6618-6619（key/间隔两条闸门的唯一调用点，含失败 tick 实参）",
     "if (!ngx_decide::should_retry_create(inst.feature_fail_key_valid, key_equal, now_ms,\n"
     "                                             inst.feature_fail_tick))",
     1, "E-2"},
    {"A-4", "key_retry 日志标记 @ 4c30041+5b:6626",
     "L\"ngx_core create_feature key_retry rw=%u rh=%u dw=%u dh=%u pq=%d preset=%d \"", 1, "E-2"},
    {"A-4", "dispatch 清锁重试 @ 4c30041+5b:6634-6638（feature_create_failed + 4 个 feature_fail_* 清零）",
     "inst.feature_create_failed = false;\n        inst.feature_fail_key_valid = false;\n"
     "        inst.feature_fail_key       = CreateFeatureInputKey {};\n"
     "        inst.feature_fail_rc        = 0;\n        inst.feature_fail_tick      = 0;",
     1, "E-2"},
    // ★ 2026-12-05（OPEN-ISSUES 原 §40）：零拷贝方向的这三个 D3D 调用原先**整个副作用**都不在任何条目里 ——
    //   把守卫恒真化 / 取反（行数不变）之后零拷贝行为会变，而 `--ledger`、决策矩阵、形状守卫全绿。
    //   本条钉「守卫行 + 被守卫语句」两行整块（守卫无花括号，被守卫语句紧跟其下一行）：
    //   改守卫、删守卫、把语句移出守卫，任一改动都让整块消失 ⇒ 红。
    //   已知代价：count=1 是「恰好等于」，将来别处出现同样两行会误红 —— 与账本既有风格一致。
    {"A-6", "dispatch_step_inputs（颜色方向零拷贝守卫 + PQ 解码或 CopyResource 分支；整块钉住）",
     "    if (!inst.zc_in_ok)\n    {\n        if (inst.pq_linear_active)\n        {\n"
     "            if (!pq_decoded_in_merged)\n"
     "                pq_decode_ok = decode_pq_color_d11(ctx, in.color, c.cdesc, inst);\n        }\n"
     "        else\n            ctx->CopyResource(inst.color.Get(), in.color);\n    }", 1, "E-2"},
    {"A-6", "dispatch_step_inputs（PQ 解码失败返回 StepResult::Stop）",
     "    if (!pq_decode_ok)\n        return StepResult::Stop;", 1, "E-2"},
    // 同上（原 §40 第二处）：输出方向的 OM 解绑。2026-12-20（优化 A）：finalize_output_d11 直写分支也调用
    //   OmBindGuard，`save_and_unbind` 不再全文件唯一 —— 本条文本靠「实例守卫条件 + 被守卫行」两行整块仍只命中 1 次。
    {"A-6", "dispatch_step_eval @ ca9f103:6575-6576（输出方向零拷贝守卫 + 被守卫的 save_and_unbind；整块两行）",
     "    if (inst.zc_out_ok)\n        om_guard.save_and_unbind(ctx);", 1, "E-2"},
    // ★ 2026-12-05（§26）：`if (rr != NVSDK_NGX_Result_Success)` 在源码出现 2 次（4354 / 6588）。
    //   上面第一条已把 4354 那处连块首语句整块钉住（count=1），6588 那处必须另给**唯一**锚：
    //   它的上一句是 `om_guard.restore();`，再加一个空行。
    //   2026-12-20（优化 A）：finalize_output_d11 直写分支也调 om_guard.restore()，`restore` 单独不再
    //   全文件唯一 —— 本条靠「restore + 空行 + 失败守卫 + {」相邻行形状仍唯一命中 1 次。
    //   ⚠️ 这段必须保持「一行 restore + 一行空行 + 一行守卫 + 一行 `{`」；把空行换成注释会假红。
    {"A-6", "dispatch eval 失败分支守卫 @ 35e558c:6586-6589（以 om_guard.restore() 为唯一锚）",
     "    om_guard.restore();\n\n    if (rr != NVSDK_NGX_Result_Success)\n    {", 1, "E-2"},
    // 2026-12-05：`++inst.eval_fail_total;` 原先**块内没有任何条目** —— 把它挪出 `if (rr != Success)`
    //   守卫块（行数不变）账本全绿（OPEN-ISSUES 第 26 节登记的洞）。子串以 8 空格开头 ⇒ 强制行首锚定
    //   ⇒ 挪到块外（4 空格）即视同该文本不存在 ⇒ 红。自证变异 A-6-M12。
    {"A-6", "dispatch_step_eval @ ca9f103:6588 守卫块内（eval 失败计数自增；钉 8 空格缩进）",
     "        ++inst.eval_fail_total;", 1, "E-2"},
    // 2026-12-05：`++inst.eval_fail_streak;` 原先未入账 —— 把它挪出那个嵌套 if（行数不变）账本全绿。
    //   子串以 12 空格开头 ⇒ 强制行首锚定 ⇒ 挪到 if 外（8 空格）即视同该文本不存在 ⇒ 红。
    //   它嵌套在 `if (!device_removed && !zc_frame)` 里：挪出去之后设备丢失与零拷贝帧的失败也会
    //   累加 streak，§3.9.7「3 次后回落原生上采样」的判据口径就被污染。自证变异 A-6-M13。
    {"A-6", "dispatch_step_eval @ ca9f103:6607（eval 失败 streak 自增；钉 12 空格缩进）",
     "            ++inst.eval_fail_streak;", 1, "E-2"},
    // 2026-12-05 计划审核实测发现：原 §40 只列了前两处，这一处同样整个副作用未入账 ——
    //   补完前两条后（那时账本 46 条）把下述守卫取反 / 恒真化，账本仍全绿。守卫与语句分两条钉：
    //   它们之间隔着 5 行（含 `#if` 诊断块与计时行），拼成一个整块会把诊断宏一起钉住。
    //   2026-12-05（补 A-6-M11）：那条语句的子串原先以实字符开头 ⇒ 不钉行首缩进 ⇒ 把它**整行挪出
    //   守卫块**（行数不变）账本仍全绿。现改为以空白开头、强制行首锚定 ⇒ 挪出去（缩进变小）会红。
    //   ⚠️ 残余（如实记录）：若有人挪出去后又刻意补回 8 个空格缩进，字面匹配仍看不出来 —— 账本拿不到
    //   结构信息，这属 OPEN-ISSUES 第 26 节的限制。
    //   守卫的取反 / 恒真化、语句的实参互换、语句移出守卫块，现分别由 A-6-M9 / M10 / M11 抓住。
    {"A-6", "dispatch_step_eval @ ca9f103:6709-6710（输出方向回写守卫 + {；取反 / 恒真化即消失）",
     "    if (!inst.zc_out_ok)\n    {", 1, "E-2"},
    {"A-6", "dispatch_step_eval（输出方向 PQ 编码/超采样下采样后处理调用；接收 bool 返回值）",
     "        if (inst.pq_linear_active || inst.downsample_needed)\n"
     "            pq_encode_ok = finalize_output_d11(ctx, in.output_target, odesc, inst);", 1, "E-2"},
    // ★ 这条**故意**以空白开头（12 空格），与上面 ① 类条目的风格相反 —— 它要证明的是「语句归属这个
    //   守卫块」，而账本只做字面匹配、拿不到结构信息 ⇒ 行首缩进是唯一能表达归属的文本特征。
    //   以空白开头的子串会被**强制行首锚定**（见 stmt_blank_kind / count_stmt），缩进一变就视同这段
    //   文本不存在 ⇒ 把语句挪到守卫块外（按自然缩进 4 空格）会红。
    {"A-6", "dispatch_step_eval @ ca9f103:6715（输出方向回写 CopyResource；全文件唯一；钉 12 空格缩进）",
     "            ctx->CopyResource(in.output_target, inst.output.Get());", 1, "E-2"},
    {"A-6", "dispatch_step_eval（PQ 编码失败返回 StepResult::Stop，位于 copy_gpu_skip_output 的 #endif 之后）",
     "    if (!pq_encode_ok)\n        return StepResult::Stop;", 1, "E-2"},
};

// criteria 白名单。合法值 = 计划 §C-4「等价判据三段式」里**本账本能证明的段**，共 2 个：
//   E-2 副作用位置等价：搬走的判据零副作用；留在调用点的副作用（日志 / 全局写 / 实例字段写）
//       语句集合与顺序不变；
//   E-3 全局终值等价：每条返回路径上 g_* 与实例字段的终值不变（纯层写不了全局 ⇒ 由剩余语句集合
//       不变推出）。
// 为什么只有这两个：E-1 是「决策等价」，只能靠**执行**（双跑矩阵逐字段比对）证明，文本账本证明不了。
// 计划 §F 的判据表完整清单共 10 条 —— F1 双跑全等 / F2 变异自证 / F3 纯层洁净与零副作用 /
//   F4 外部契约不变 / F5 2a 结构守卫全绿 / F6 副作用账本 L1（即本判据）/ F7 编译与产物真重编 /
//   F8 diff 形状 / F9 无新增热路径开销 / F10 日志形状守恒；其中只有 F6 消费 E-2 / E-3。
// 非法值 ⇒ 红：否则 criteria 只是装饰，写错也全绿（审核实测 criteria="NOT-A-CRITERION" 仍打出
//   「L1 账本 2 条」并 EXIT=0）。
const char *kCriteriaWhitelist[] = {"E-2", "E-3"};
constexpr size_t kCriteriaWhitelistCount = 2;

bool criteria_is_legal(const std::string &criteria)
{
    for (size_t i = 0; i < kCriteriaWhitelistCount; ++i)
    {
        if (criteria == kCriteriaWhitelist[i])
            return true;
    }
    return false;
}

std::string criteria_list_text()
{
    std::string s;
    for (size_t i = 0; i < kCriteriaWhitelistCount; ++i)
        s += std::string(i == 0 ? "" : " / ") + kCriteriaWhitelist[i];
    return s;
}

struct LedgerFinding
{
    std::string cand;
    std::string stmt;
    std::string detail;   // 完整失败文本（必须带 cand / old_span / stmt / expected / actual 要素）
    std::string id = "L1"; // 失败类别：L1 = 计数/顺序；L1-dup = 重复认领；L1-criteria = 非法判据 ID
};

struct LedgerEvaluation
{
    std::vector<std::string> ok_lines;   // 逐条 OK 行（计划 §F6 的打印格式）
    std::vector<LedgerFinding> findings; // 每条 = 一条失败
};

// 位置 → 1-based 行号。相对顺序的报错必须给出行号，否则「顺序倒退」这句话定位不到坏例。
size_t line_of(const std::string &text, size_t pos)
{
    size_t line = 1;
    for (size_t i = 0; i < pos && i < text.size(); ++i)
        line += (text[i] == '\n') ? 1 : 0;
    return line;
}

// 子串首字节的空白类别。**以空白开头的子串钉的是「行首缩进 + 语句」**：它是行内起点，所以匹配起点可以在
//   这行的缩进空白里任意后移 —— 12 空格前缀在 16 空格缩进下，「后 12 个空格 + 语句」依然构成命中、count
//   仍为 1 ⇒ 块首行缩进被改成 +1 / +4 / +8 都算命中（实测三条全绿，判据以为钉住了位置，其实没有）。
//   故这类子串必须要求命中落在**行首**，见 count_stmt。
//
// 只认 ASCII 空格与 Tab 两种缩进字符（账本全部条目的首字节都是 0x20）。别的「视觉空白」——
//   全角空格 U+3000、NBSP U+00A0、U+2000–U+200A、U+202F、U+205F、\v、\f —— 既不是实字符
//   （起点照样能在空白串里滑动），又不被认成空白 ⇒ 会**悄悄退回**非锚定老路径，洞照旧（审核探针实测
//   U+3000 开头时 starts_with_blank 返回 0）。今天没有这种条目，属潜伏问题，故 fail-closed：
//   首字节是这类空白就**直接报错**，要求改用 ASCII 空格，而不是猜它想要哪种锚定。
enum class BlankKind
{
    kNone,  // 首字符是实字符（含 ASCII 标点）：不适用行首锚定
    kAscii, // ASCII 空格 / Tab：账本约定的缩进字符 ⇒ 必须行首锚定
    kOther, // 其它空白字符：判据不解释 ⇒ fail-closed（见 evaluate_side_effects 的 L1-blank）
};

BlankKind stmt_blank_kind(const std::string &s)
{
    if (s.empty())
        return BlankKind::kNone;
    const unsigned char b0 = static_cast<unsigned char>(s[0]);
    if (b0 == ' ' || b0 == '\t')
        return BlankKind::kAscii;
    if (b0 == '\v' || b0 == '\f')
        return BlankKind::kOther;
    const std::string head = s.substr(0, 3);
    if (head.size() >= 2 && static_cast<unsigned char>(head[0]) == 0xC2 &&
        static_cast<unsigned char>(head[1]) == 0xA0) // U+00A0 NBSP
        return BlankKind::kOther;
    if (head.size() >= 3 && static_cast<unsigned char>(head[0]) == 0xE2 &&
        static_cast<unsigned char>(head[1]) == 0x80 && static_cast<unsigned char>(head[2]) >= 0x80 &&
        static_cast<unsigned char>(head[2]) <= 0x8A) // U+2000–U+200A
        return BlankKind::kOther;
    if (head == "\xE2\x80\xAF" || head == "\xE2\x81\x9F" || head == "\xE3\x80\x80") // U+202F / U+205F / U+3000
        return BlankKind::kOther;
    return BlankKind::kNone;
}

// 行首锚定的匹配：need_line_start 时只接受「pos == 0 或前一字节是 '\n'」的命中，否则**跳过并继续找**
//   （不能直接判失败：同一块在后面还有合法出现时，前面那处行内命中只是噪声，判失败会造出假红）。
//   needle 不以空白开头时退回普通 find：它的起点不可能在同一段空白里滑动（起点字符是实字符），
//   且这类子串钉的是「语句文本 + 块内换行 / 缩进」，**不**钉该语句在自己那一行的起始列 ——
//   这条边界如实写在这里，不夸大成「整块被位置钉死」。
size_t find_stmt_pos(const std::string &hay, const std::string &needle, size_t from, bool need_line_start)
{
    if (needle.empty())
        return std::string::npos;
    size_t pos = hay.find(needle, from);
    if (!need_line_start)
        return pos;
    while (pos != std::string::npos)
    {
        if (pos == 0 || hay[pos - 1] == '\n')
            return pos;
        pos = hay.find(needle, pos + 1);
    }
    return std::string::npos;
}

struct StmtHits
{
    size_t count   = 0;               // 行首锚定后的命中次数（判据用的就是它）
    size_t first   = std::string::npos; // 首个**合法**命中位置（相对顺序判据用它）
    size_t skipped = 0;               // 因不在行首被跳过的命中次数（只用于失败信息：区分「缩进被改」与「语句没了」）
};

StmtHits count_stmt(const std::string &hay, const std::string &needle, bool need_line_start)
{
    StmtHits h;
    size_t from = 0;
    while (true)
    {
        const size_t pos = find_stmt_pos(hay, needle, from, need_line_start);
        if (pos == std::string::npos)
            break;
        if (h.first == std::string::npos)
            h.first = pos;
        ++h.count;
        from = pos + needle.size();
    }
    if (need_line_start)
    {
        const size_t raw = count_sub(hay, needle.c_str());
        h.skipped = (raw > h.count) ? (raw - h.count) : 0;
    }
    return h;
}

// 「行首缩进被**减小**」的判定：把子串**首行**的前导空白去掉，再找「前面同一行内只有空白、且空白比登记的
//   少」的命中 —— 命中即说明语句还在，只是行首缩进比登记的浅（例：登记 12 空格，源码被改成 8 空格 ⇒
//   原串行内、行首都找不到；去掉前导空白的同一语句却仍在行首之后 8 格处）。
//   没有它，「缩进变小」会被报成「语句被搬走 / 文本被改写」，把维护者引去查错误的方向。
//   只处理首行缩进（整块一起缩进的形态不在本判据范围内：那种改动会让子串后续行也对不上，如实报「语句被
//   搬走」即可，不猜）。实字符开头的子串没有可去掉的缩进，直接不适用。
size_t find_shallow_indent_match(const std::string &hay, const std::string &needle)
{
    size_t k = 0;
    while (k < needle.size() && (needle[k] == ' ' || needle[k] == '\t'))
        ++k;
    if (k == 0 || k == needle.size())
        return std::string::npos;
    const std::string rest = needle.substr(k);
    size_t pos = 0;
    while ((pos = hay.find(rest, pos)) != std::string::npos)
    {
        const size_t nl = hay.rfind('\n', pos);
        const size_t line_start = (nl == std::string::npos) ? 0 : nl + 1;
        bool blank_prefix = true;
        for (size_t i = line_start; i < pos; ++i)
        {
            if (hay[i] != ' ' && hay[i] != '\t')
            {
                blank_prefix = false;
                break;
            }
        }
        if (blank_prefix && pos - line_start < k)
            return pos;
        ++pos;
    }
    return std::string::npos;
}

// 纯函数：给定「账本 + 剥注释后的文本」，产出逐条 OK 行与失败列表。**不打印、不计失败** ——
//   这样 --ledger 与 --ledger-selftest 跑的是同一个判据实现（自证证明的不是另一套代码）。
LedgerEvaluation evaluate_side_effects(const std::vector<SideEffectEntry> &entries, const std::string &stripped)
{
    LedgerEvaluation ev;
    std::vector<size_t> first(entries.size(), std::string::npos);
    std::vector<bool> duplicate(entries.size(), false);

    // 已知边界（N-1，本批只登记、不实现）：两条**不同** stmt 指向**同一源码行**时，两条计数各自都成立 ⇒
    //   全绿（审核实测 mut_sameline）。危害低：两条 == 各自仍有效，只是「两个候选在证明同一行」这件事没被
    //   发现；重叠判定要引入「行区间归并 / 候选-源码行映射」的新范围，不在脚手架修订批里扩。下面 ① 只拦
    //   「同一 stmt 重复登记」，不拦「同行别名」。
    //
    // ① 唯一性（L1-dup）：同一 stmt 被两个候选重复认领 ⇒ 两边的「恰好等于」会互相掩盖 —— 任何一处
    //   多一次都会同时满足两条，E-2 / E-3 的 == 失去区分力。只报后登记的条目（前一条照常判定）。
    for (size_t i = 0; i < entries.size(); ++i)
    {
        const std::string stmt_i = (entries[i].stmt != nullptr) ? entries[i].stmt : "";
        if (stmt_i.empty())
            continue;
        for (size_t j = i + 1; j < entries.size(); ++j)
        {
            const std::string stmt_j = (entries[j].stmt != nullptr) ? entries[j].stmt : "";
            if (stmt_j != stmt_i)
                continue;
            const std::string cand_i = (entries[i].cand != nullptr) ? entries[i].cand : "";
            const std::string cand_j = (entries[j].cand != nullptr) ? entries[j].cand : "";
            duplicate[j] = true;
            ev.findings.push_back({cand_j, stmt_j,
                                   "cand=" + cand_j + " 的 stmt=\"" + stmt_j + "\" 与 cand=" + cand_i +
                                       " 重复登记（L1-dup）：同一批语句被两个候选重复认领 ⇒ E-2 / E-3 的"
                                       "「恰好等于」会互相掩盖（任何一处多一次都会同时满足两边）",
                                   "L1-dup"});
        }
    }

    for (size_t i = 0; i < entries.size(); ++i)
    {
        if (duplicate[i])
            continue;
        const SideEffectEntry &e = entries[i];
        const std::string cand = (e.cand != nullptr) ? e.cand : "";
        const std::string span = (e.old_span != nullptr) ? e.old_span : "";
        const std::string stmt = (e.stmt != nullptr) ? e.stmt : "";
        // ② criteria 必须是白名单里的真实判据 ID：写错等于没写（否则 criteria 只是装饰，见 kCriteriaWhitelist）。
        const std::string criteria = (e.criteria != nullptr) ? e.criteria : "";
        if (!criteria_is_legal(criteria))
        {
            ev.findings.push_back({cand, stmt,
                                   "cand=" + cand + " 的 criteria=\"" + criteria + "\" 不在白名单 {" +
                                       criteria_list_text() + "}：非法判据 ID（写错等于没写，条目会变成装饰）",
                                   "L1-criteria"});
            continue;
        }
        if (stmt.empty())
        {
            ev.findings.push_back({cand, stmt,
                                   "cand=" + cand + " old_span=\"" + span +
                                       "\" 的子串为空：空串匹配恒真（0 次也算命中）⇒ 条目空转"});
            continue;
        }
        if (e.count <= 0)
        {
            ev.findings.push_back({cand, stmt, "cand=" + cand + " old_span=\"" + span + "\" stmt=\"" + stmt +
                                                    "\" 登记次数=" + std::to_string(e.count) +
                                                    "：账本条目必须登记 > 0 次（否则这条判据恒真）"});
            continue;
        }
        // ★ 行首锚定（独立审核指出：块首行的缩进可以在同一段空白里滑动后移起点，12 空格前缀在 16 空格
        //   缩进下「后 12 个空格 + 语句」依然命中，count 不变 ⇒ 缩进加深也能全绿）。故子串以空白开头时，
        //   命中必须落在行首，缩进才算被钉住（详见 stmt_blank_kind / find_stmt_pos 上方注释）。
        const BlankKind blank = stmt_blank_kind(stmt);
        if (blank == BlankKind::kOther)
        {
            // fail-closed：判据不认识这种空白字符 ⇒ 既锚定不了、也不能退回非锚定路径（那等于洞还在）。
            ev.findings.push_back({cand, stmt,
                                   "cand=" + cand + " old_span=\"" + span + "\" stmt=\"" + stmt +
                                       "\" 的首字节是非 ASCII 空白（全角空格 / NBSP / \\v / \\f 之类）："
                                       "账本缩进只认 ASCII 空格与 Tab，这类字符会绕过行首锚定"
                                       "（缩进加深仍能命中）⇒ 请把子串首行缩进改成 ASCII 空格",
                                   "L1-blank"});
            continue;
        }
        const bool need_line_start = (blank == BlankKind::kAscii);
        const StmtHits hits = count_stmt(stripped, stmt, need_line_start);
        first[i] = hits.first;
        const size_t actual = hits.count;
        if (actual != static_cast<size_t>(e.count))
        {
            std::string detail = "cand=" + cand + " old_span=\"" + span + "\" stmt=\"" + stmt +
                                 "\" expected=" + std::to_string(e.count) + " actual=" + std::to_string(actual);
            // 失败文案必须指向**真实成因**（两种误报都被实测抓到过）：
            //   ① actual == 0 但有行内命中被跳过 ⇒ 是缩进被**加深**（原串仍在，只是不在行首）；
            //   ② actual == 0、行内也没有，但「去掉首行前导空白的同一语句」在行首出现 ⇒ 是缩进被**减小**；
            //      这两种都还留着语句本身，报成「语句被搬走」会把人引去查错误的方向。
            //   ③ actual > 0 但仍有行内命中（多站点条目只改了一处）⇒ 少/多命中那句后面必须补一句，
            //      否则「少命中」会被读成「合并或删除」。
            if (actual == 0 && hits.skipped > 0)
                detail += "（0 命中：子串以空白开头 ⇒ 钉的是「行首缩进 + 语句」，另有 " +
                          std::to_string(hits.skipped) +
                          " 处只在行内命中、不在行首 —— 该行缩进被加深，视同这段文本已不存在）";
            else if (actual == 0)
            {
                const size_t shallow = need_line_start ? find_shallow_indent_match(stripped, stmt) : std::string::npos;
                if (shallow != std::string::npos)
                    detail += "（0 命中：语句还在 —— 去掉首行前导空白的同一语句仍在行首命中（第 " +
                              std::to_string(line_of(stripped, shallow)) +
                              " 行）⇒ 该语句的行首缩进被**减小**（变浅），视同这段文本已不存在；"
                              "确属有意重排 ⇒ 同批更新条目的缩进与 old_span）";
                else
                    detail += "（0 命中：语句被搬走 / 文本被改写 / 换错了文件）";
            }
            else
            {
                detail += (actual < static_cast<size_t>(e.count)) ? "（少命中：有语句被合并或被删"
                                                                 : "（多命中：有语句被复制或被拆成两处";
                if (hits.skipped > 0)
                    detail += "；另有 " + std::to_string(hits.skipped) +
                              " 处只在行内命中、不在行首 —— 这些站点的行首缩进被改动，不计入命中";
                detail += "）";
            }
            ev.findings.push_back({cand, stmt, detail});
            continue;
        }
        // old_span 必须真的出现在输出里（§C-4 的「旧代码行段」要素）：人才能在漂移时看到它。
        ev.ok_lines.push_back("OK cand=" + cand + " old_span=\"" + span + "\" stmt=\"" + stmt +
                              "\" count=" + std::to_string(actual) + " order=" + std::to_string(i + 1));
    }
    // ③ 相对顺序：按**首次命中位置**升序的秩必须等于登记顺序（1-based）。只在两端都命中时判 ——
    //   0 命中的条目已由计数判据报红，这里再报一条只会把同一个坏例算两次。
    for (size_t i = 1; i < entries.size(); ++i)
    {
        if (duplicate[i] || duplicate[i - 1])
            continue;
        if (first[i - 1] == std::string::npos || first[i] == std::string::npos)
            continue;
        if (first[i] >= first[i - 1])
            continue;
        const std::string cand = (entries[i].cand != nullptr) ? entries[i].cand : "";
        const std::string span = (entries[i].old_span != nullptr) ? entries[i].old_span : "";
        const std::string stmt = (entries[i].stmt != nullptr) ? entries[i].stmt : "";
        ev.findings.push_back({cand, stmt,
                               "cand=" + cand + " old_span=\"" + span + "\" stmt=\"" + stmt +
                                   "\" 相对顺序倒退：登记为 order=" + std::to_string(i + 1) + "，实际首现行 " +
                                   std::to_string(line_of(stripped, first[i])) + " 早于上一条（order=" +
                                   std::to_string(i) + "）的首现行 " +
                                   std::to_string(line_of(stripped, first[i - 1]))});
    }
    return ev;
}

// 打印一次账本判定：先逐条 OK，再逐条 FAIL（FAIL 计入 failures）。
void report_ledger(const LedgerEvaluation &ev, Ctx &c, const char *id)
{
    for (const std::string &line : ev.ok_lines)
        std::printf("  %s\n", line.c_str());
    for (const LedgerFinding &f : ev.findings)
        c.bad(f.id.empty() ? id : f.id.c_str(), f.detail);
}

const char *kBackendRel = "NgxBackend.cpp";

// A-1-M3 / A-1-M4：把**真实** NgxBackend.cpp 的剥注释文本里的唯一子串替换掉，再用与 --ledger 完全同一套
//   evaluate_side_effects 判账本。返回「是否恰好 1 条红」；fails 直接收 detail（含 cand / old_span /
//   stmt / expected / actual），让 --selfcheck 的 expect_red 仍按字段定位，而不是只看「红了」。
bool run_ledger_mutation(const std::string &dir, const char *from, const char *to,
                         std::vector<std::string> &fails, std::string &err)
{
    std::vector<std::string> lines;
    std::string joined;
    std::string raw_joined;
    if (!load_text(dir + "/" + kBackendRel, lines, joined, raw_joined, err))
        return false;
    const size_t pos = joined.find(from);
    if (pos == std::string::npos)
    {
        err = std::string("变异锚点不存在：") + from;
        return false;
    }
    if (joined.find(from, pos + std::strlen(from)) != std::string::npos)
    {
        err = std::string("变异锚点命中多次（账本要求唯一）：") + from;
        return false;
    }
    std::string mutated = joined;
    mutated.replace(pos, std::strlen(from), to);
    const LedgerEvaluation ev = evaluate_side_effects(kSideEffects, mutated);
    for (const LedgerFinding &f : ev.findings)
        fails.push_back(f.detail);
    return ev.findings.size() == 1;
}

// A-6-M5 / A-6-M6：把唯一子串**移动到**另一个唯一锚点之前，再跑与 --ledger 完全同一套判据。
//   为什么不复用 run_ledger_mutation 的「替换成空串」：审核实测的是上移 / 下移。删除虽然也会让位置块红，
//   但证不到「原位置产生空洞、目标位置多出文本」这条真实形态；移动还会让锚点前后的上下文同时变化，
//   比删除更接近事故。锚点必须在移除 block 之后重新查找（block 在锚点之前时，原位置会偏移）。
bool run_ledger_move_mutation(const std::string &dir, const char *block, const char *anchor,
                              std::vector<std::string> &fails, std::string &err)
{
    std::vector<std::string> lines;
    std::string joined;
    std::string raw_joined;
    if (!load_text(dir + "/" + kBackendRel, lines, joined, raw_joined, err))
        return false;
    const size_t block_len = std::strlen(block);
    const size_t block_pos = joined.find(block);
    if (block_pos == std::string::npos)
    {
        err = std::string("移动变异块不存在：") + block;
        return false;
    }
    if (joined.find(block, block_pos + block_len) != std::string::npos)
    {
        err = std::string("移动变异块命中多次（账本要求唯一）：") + block;
        return false;
    }
    std::string mutated = joined;
    mutated.erase(block_pos, block_len);
    const size_t anchor_len = std::strlen(anchor);
    const size_t anchor_pos = mutated.find(anchor);
    if (anchor_pos == std::string::npos)
    {
        err = std::string("移动目标锚点不存在：") + anchor;
        return false;
    }
    if (mutated.find(anchor, anchor_pos + anchor_len) != std::string::npos)
    {
        err = std::string("移动目标锚点命中多次（账本要求唯一）：") + anchor;
        return false;
    }
    mutated.insert(anchor_pos, block);
    const LedgerEvaluation ev = evaluate_side_effects(kSideEffects, mutated);
    for (const LedgerFinding &f : ev.findings)
        fails.push_back(f.detail);
    return ev.findings.size() == 1;
}

// 载入被扫的生产文件（只读；NgxBackend.cpp 一行不许动）。fail-closed 四道，任一道不过都返回 false：
//   ① 文件缺失 / 打不开；② 剥注释失败（含 R"( 命中）；③ 剥注释后 0 行 / 无任何非空行；
//   ④ 子串抽不到（空串）由条目判据报。绝不允许「扫了个空文件所以 0 命中」。
bool load_side_effect_source(const std::string &path, std::vector<std::string> &lines, std::string &joined,
                             std::string &raw_joined, std::string &err)
{
    if (!load_text(path, lines, joined, raw_joined, err))
        return false;
    if (lines.empty())
    {
        err = "剥注释后 0 行：" + path + "（空文件 / 读成空 ⇒ 所有「次数恰好等于」都会被 0 次满足）";
        return false;
    }
    size_t non_blank = 0;
    for (const std::string &s : lines)
        non_blank += trim_copy(s).empty() ? 0 : 1;
    if (non_blank == 0)
    {
        err = "剥注释后没有任何非空行：" + path + "（同上，fail-closed）";
        return false;
    }
    return true;
}

// L1 源文件身份闸门：替代早期易漂移的精确物理行数基线与跨文件 L1-xref。
//   三道都必须过（fail-closed）：
//     ① 剥注释后的四条有序结构锚（namespace ngx { / guarded_destroy / dispatch_step_eval /
//        should_release_all）各恰好命中 1 次，且在 stripped 上严格递增（防头部/中段/尾部截断或乱序拼接）；
//     ② 未剥注释原文（raw_joined）上的头锚 `namespace ngx {` 与尾锚 `} // namespace ngx` 各恰好命中 1 次，
//        且头锚在尾锚之前；
//     ③ 尾锚 `} // namespace ngx` 在 raw_joined 坐标系下距文件末尾不超过 kTailMaxDistanceFromEof（10）行
//        （防末尾截断 1 行或末尾追加大段未知内容）。
const char *kBackendAnchors[] = {
    "namespace ngx {",
    "static bool guarded_destroy(NVSDK_NGX_Parameter *params, unsigned long *crash_code)",
    "static StepResult dispatch_step_eval(DispatchContext &c)",
    "bool should_release_all()",
};
constexpr size_t kBackendAnchorCount = sizeof(kBackendAnchors) / sizeof(kBackendAnchors[0]);
const char *kBackendRawHeadAnchor = "namespace ngx {";
const char *kBackendRawTailAnchor = "} // namespace ngx";

bool check_backend_identity(const std::vector<std::string> &lines, const std::string &stripped,
                            const std::string &raw_joined, Ctx &c)
{
    bool ok = true;
    size_t anchor_pos[kBackendAnchorCount] {};
    for (size_t i = 0; i < kBackendAnchorCount; ++i)
    {
        const size_t hits = count_sub(stripped, kBackendAnchors[i]);
        std::printf("  L1 内容锚 %zu/%zu 实测 %zu 次（期望恰好 1 次）: %s\n", i + 1, kBackendAnchorCount, hits,
                    kBackendAnchors[i]);
        if (hits != 1)
        {
            c.bad("L1-load", "内容锚命中 " + std::to_string(hits) + " 次（期望恰好 1 次）：" + kBackendAnchors[i] +
                                 "（文件被截断、改名或换错源文件会立刻红）");
            ok = false;
        }
        else
        {
            anchor_pos[i] = stripped.find(kBackendAnchors[i]);
        }
    }
    if (ok)
    {
        for (size_t i = 1; i < kBackendAnchorCount; ++i)
        {
            if (anchor_pos[i - 1] >= anchor_pos[i])
            {
                c.bad("L1-load", std::string("内容锚相对顺序倒置：") + kBackendAnchors[i - 1] + " 必须早于 " +
                                     kBackendAnchors[i]);
                ok = false;
            }
        }
    }
    const size_t raw_head_hits = count_sub(raw_joined, kBackendRawHeadAnchor);
    const size_t raw_tail_hits = count_sub(raw_joined, kBackendRawTailAnchor);
    std::printf("  L1 原文尾锚实测 %zu 次（期望恰好 1 次）: %s\n", raw_tail_hits, kBackendRawTailAnchor);
    if (raw_head_hits != 1)
    {
        c.bad("L1-load", "原文头锚命中 " + std::to_string(raw_head_hits) + " 次（期望恰好 1 次）：" +
                             kBackendRawHeadAnchor);
        ok = false;
    }
    if (raw_tail_hits != 1)
    {
        c.bad("L1-load", "原文尾锚命中 " + std::to_string(raw_tail_hits) + " 次（期望恰好 1 次）：" +
                             kBackendRawTailAnchor + "（末尾截断 1 行即红）");
        ok = false;
    }
    if (raw_head_hits == 1 && raw_tail_hits == 1)
    {
        const size_t raw_head_pos = raw_joined.find(kBackendRawHeadAnchor);
        const size_t raw_tail_pos = raw_joined.find(kBackendRawTailAnchor);
        if (raw_head_pos >= raw_tail_pos)
        {
            c.bad("L1-load", "原文头尾锚顺序倒置（namespace ngx { 必须早于 } // namespace ngx）");
            ok = false;
        }
        else
        {
            const size_t raw_total = raw_line_count(raw_joined);
            const size_t tail_line = line_number_at(raw_joined, raw_tail_pos);
            if (raw_total < tail_line || (raw_total - tail_line) > kTailMaxDistanceFromEof)
            {
                const size_t dist = (raw_total >= tail_line) ? (raw_total - tail_line) : 0;
                c.bad("L1-load", "原文尾锚距文件末尾 " + std::to_string(dist) + " 行，超过上限 " +
                                     std::to_string(kTailMaxDistanceFromEof) + " 行（共 " +
                                     std::to_string(raw_total) + " 行，尾锚在第 " + std::to_string(tail_line) +
                                     " 行）");
                ok = false;
            }
        }
    }
    if (ok)
        std::printf("  L1 源文件身份：NgxBackend.cpp %zu 行（剥注释后），%zu/%zu 条内容锚有序命中且尾锚距末尾 ≤ %zu 行\n",
                    lines.size(), kBackendAnchorCount, kBackendAnchorCount, kTailMaxDistanceFromEof);
    return ok;
}

void run_side_effect_ledger(const std::string &dir, Ctx &c)
{
    c.note("--- L1 副作用账本（计划 §C-4 的 E-2 / E-3 段：扫 NgxBackend.cpp 剥注释后的文本）---");
    std::vector<std::string> lines;
    std::string joined;
    std::string raw_joined;
    std::string err;
    if (!load_side_effect_source(dir + "/" + kBackendRel, lines, joined, raw_joined, err))
    {
        const bool not_found = err.rfind("无法打开", 0) == 0;
        c.bad("L1-load", err + (not_found ? "（源码目录实参对不对？账本判据必须扫到真文件才算数）" : ""));
        return;
    }
    std::printf("  L1 源文件 %s：%zu 行（剥注释后）\n", kBackendRel, lines.size());
    // 先过源文件身份：截断 / 换错文件时账本判定（尤其空表）会假绿，必须在此拦下。
    if (!check_backend_identity(lines, joined, raw_joined, c))
        return;
    if (kSideEffects.empty())
    {
        std::printf("  账本 0 条（kSideEffects 无条目）：空表不证明机制没问题 —— --ledger-selftest 用内存变异 +"
                    " 落盘副本证明同一套判据会红\n");
        return;
    }
    const LedgerEvaluation ev = evaluate_side_effects(kSideEffects, joined);
    report_ledger(ev, c, "L1");
    if (ev.findings.empty())
        std::printf("  L1 账本 %zu 条：全部恰好命中且相对顺序未倒退\n", kSideEffects.size());
    // A-3 的账本构成（为什么是「3 条」，且三条都不是映射本身）：
    //   ① 映射本身**不登记** —— 它零 g_ 写、零日志（机械证据是上面已跑完的 L2-2 log_ngx=0 / L2-3
    //      g_[a-z]=0）；给它编一条 count=0 的条目正是恒真的空断言（§五.1 明令禁止），故不编。
    //   ② 真正登记的是**硬边界**：两个 ffx12:: accessor 的读数必须留在调用点。剥注释后
    //      ffx12::depth_inverted() / ffx12::motion_vectors_jittered() 全文件各 3 次 = 三个读取站点各 1 次
    //      （① flags_input_bits 壳 ② build_create_flags 的 ev.bits 段 ③ 同函数的 cf 段，后者是
    //      map_create_flags 的输入）；三条站点级整块条目逐站点钉住，删读 / 换序 / 条件读任一改动
    //      都会让对应整块子串消失 ⇒ 红。此前只能靠人剥注释数（见 kSideEffects 上方长注释）。
    std::printf("  A-3 条目构成：映射零副作用（不编 count=0 空条目）；硬边界（accessor 读数不搬）由 3 条"
                "站点级计数条目钉住\n");
}

// ===========================================================================
// 账本自证（--ledger-selftest）：空表 + 「实现了」两条都不足以证明判据会红。
//
// 这里用与 --ledger **同一套** evaluate_side_effects 跑 9 次，断言「变红集合恰好等于期望集合」：
//   S-0 基线正对照：真实子串 + 真实次数 ⇒ 必须 0 条失败（否则后面 6 条红得没有意义：分不清是机制
//       对还是装载器坏了 —— AGENTS.md §三 #24 先证明检测器活着）；
//   S-1 次数 +1 ⇒ 必须恰好 1 条，且报出 expected / actual；
//   S-2 子串改成不存在的串 ⇒ 必须恰好 1 条，且报 0 命中；
//   S-3 把源文件换成一个**不含该串**的临时副本（真落盘、真读回）⇒ 必须恰好 1 条；
//   S-4 两条真实子串**反着登记** ⇒ 必须恰好 1 条「相对顺序倒退」；
//   S-5 criteria 改成白名单外的值 ⇒ 必须恰好 1 条（否则 criteria 只是装饰，写错也全绿）；
//   S-6 同一 stmt 被两个候选重复登记 ⇒ 必须恰好 1 条 L1-dup（否则两条「恰好等于」互相掩盖）；
//   S-7 空白开头 needle 只在**行内**命中 ⇒ 必须恰好 1 条，且文案点明「另有 N 处只在行内命中」
//       （文案退化成「语句被搬走」就没人管得住这种改动）；
//   S-8 行内噪声 + 后面一处**行首**命中 ⇒ 必须**全绿**（跳过而不是判死：否则同块后面还有合法出现时会假红）。
// 任何一条「期望红却全绿」都记失败：那说明判据是恒绿的。
// ===========================================================================
const char *kSelftestStmt = "g_release_all.exchange(true";
const char *kSelftestStmt2 = "g_hdr_mode = ";
const char *kSelftestMissing = "__ngx_decisions_ledger_selftest_missing_statement__";

bool run_ledger_selftest(const std::string &dir)
{
    std::printf("=== NgxDecisionsTest --ledger-selftest ===\n");
    std::printf("源码目录 = %s\n", dir.c_str());
    Ctx c;
    int checks = 0;

    // 期望条数：任何一条不符即记失败（「期望红却全绿」＝判据是恒绿的）。
    auto expect_findings = [&](const LedgerEvaluation &ev, size_t want, const char *what) {
        ++checks;
        if (ev.findings.size() != want)
            c.bad("selftest", std::string(what) + "：变红条数 = " + std::to_string(ev.findings.size()) +
                                   "（期望 " + std::to_string(want) + "）");
    };
    // 报错文本必须带定位信息，缺了它「红」也定不到坏例（计划 §C-4 对失败信息的要求）。
    auto expect_text = [&](const LedgerEvaluation &ev, const char *needle, const char *what) {
        ++checks;
        if (ev.findings.empty() || ev.findings[0].detail.find(needle) == std::string::npos)
            c.bad("selftest", std::string(what) + " 的报错文本里缺 \"" + needle + "\"");
    };
    // 把判据自己打出来的红文本原样贴一行（只贴一次：每条变异只该有一条红）。
    auto show_red = [&](const LedgerEvaluation &ev, const char *what) {
        if (!ev.findings.empty())
            std::printf("    [期望红] %s FAIL [%s] %s\n", what, ev.findings[0].id.c_str(),
                        ev.findings[0].detail.c_str());
    };
    // caught 日志**不许无条件打印**：只有该变异真的产生了恰好 1 条期望红才说「caught」；
    //   否则说「未捕获」并由上面的 FAIL selftest 行承担 —— 审核实测拆掉计数判据后，
    //   「[S-1] …caught（期望红、实测红）」仍照打，与「变红条数 = 0」同屏 ⇒ 日志撒谎
    //   （AGENTS.md §二.2 注释/日志必须与代码一致、§三 #11 死代码与假日志）。
    auto show_caught = [&](const LedgerEvaluation &ev, const std::string &what) {
        if (ev.findings.size() == 1)
            std::printf("    %s：caught（期望红、实测红）\n", what.c_str());
        else
            std::printf("    %s：未捕获（期望 1 条红，实测 %zu 条）—— 见上面的 FAIL selftest 行\n", what.c_str(),
                        ev.findings.size());
    };

    const std::string src = dir + "/" + kBackendRel;
    std::vector<std::string> lines;
    std::string joined;
    std::string raw_joined;
    std::string err;
    if (!load_side_effect_source(src, lines, joined, raw_joined, err))
    {
        c.bad("selftest", std::string("载入 ") + kBackendRel + " 失败：" + err);
        std::printf("=== ledger-selftest: %d checks, %d failures ===\n", checks, c.fails);
        return false;
    }
    // 自证也先过源文件身份：截断 / 换错文件时「真实次数」本身就不成立，后面的变异全部无意义。
    if (!check_backend_identity(lines, joined, raw_joined, c))
    {
        std::printf("=== ledger-selftest: %d checks, %d failures ===\n", checks, c.fails);
        return false;
    }
    const size_t real = count_sub(joined, kSelftestStmt);
    if (real == 0)
    {
        c.bad("selftest", std::string("自证子串 \"") + kSelftestStmt + "\" 在 " + kBackendRel +
                               " 里 0 命中：自证无法成立（该语句被改名 / 搬走 ⇒ 同步 kSelftestStmt）");
        std::printf("=== ledger-selftest: %d checks, %d failures ===\n", checks, c.fails);
        return false;
    }
    const std::string real_txt = std::to_string(real);
    std::printf("  自证子串 \"%s\" 在 %s 里命中 %zu 次（作为「真实登记值」）\n", kSelftestStmt, kBackendRel, real);

    // S-0 基线正对照。
    {
        const std::vector<SideEffectEntry> base = {
            {"SELFTEST", "基线正对照", kSelftestStmt, static_cast<int>(real), "E-2"}};
        const LedgerEvaluation ev = evaluate_side_effects(base, joined);
        expect_findings(ev, 0, "S-0 基线（真实子串 + 真实次数）必须全绿");
        ++checks;
        if (ev.ok_lines.size() != 1)
            c.bad("selftest", "S-0 基线应打印 1 条 OK，实测 " + std::to_string(ev.ok_lines.size()) + " 条");
        else
            std::printf("    [S-0] %s ⇒ 绿（同一套判据在正确输入上不报红）\n", ev.ok_lines[0].c_str());
    }

    // S-1 次数 +1。
    {
        const std::vector<SideEffectEntry> mut = {
            {"SELFTEST", "次数 +1", kSelftestStmt, static_cast<int>(real) + 1, "E-2"}};
        const LedgerEvaluation ev = evaluate_side_effects(mut, joined);
        expect_findings(ev, 1, "S-1 次数 +1 必须恰好红 1 条");
        expect_text(ev, ("expected=" + std::to_string(real + 1)).c_str(), "S-1");
        expect_text(ev, ("actual=" + real_txt).c_str(), "S-1");
        show_red(ev, "[S-1]");
        show_caught(ev, "[S-1] 次数 +1");
    }

    // S-2 子串改成不存在的串。
    {
        const std::vector<SideEffectEntry> mut = {
            {"SELFTEST", "子串改成不存在的串", kSelftestMissing, 1, "E-2"}};
        const LedgerEvaluation ev = evaluate_side_effects(mut, joined);
        expect_findings(ev, 1, "S-2 子串不存在必须恰好红 1 条");
        expect_text(ev, "0 命中", "S-2");
        expect_text(ev, kSelftestMissing, "S-2");
        show_red(ev, "[S-2]");
        show_caught(ev, "[S-2] 子串改成不存在的串");
    }

    // S-3 换文件：真写一个不含该串的副本，再用**同一个装载器**读回。
    //   变异必须真的施加成功才谈得上「判据抓到了」：先断言副本内容与原文件不同、且不含该串。
    {
        std::filesystem::path tmp;
        std::string werr;
        ++checks;
        if (!write_probe_file("ngx_decisions_ledger_selftest_copy.cpp",
                              "inline bool ngx_decisions_ledger_selftest_copy()\n{\n    return true;\n}\n", tmp,
                              werr))
            c.bad("selftest", "S-3 副本写不落盘：" + werr);
        else
        {
            std::vector<std::string> copy_lines;
            std::string copy_joined;
            std::string copy_raw_joined;
            std::string copy_err;
            ++checks;
            if (!load_side_effect_source(tmp.string(), copy_lines, copy_joined, copy_raw_joined, copy_err))
                c.bad("selftest", "S-3 副本读不回来：" + copy_err);
            else if (copy_joined == joined || count_sub(copy_joined, kSelftestStmt) != 0)
                c.bad("selftest", "S-3 副本里仍含自证子串或与原文件相同：换文件变异没施加成功");
            else
            {
                const std::vector<SideEffectEntry> mut = {
                    {"SELFTEST", "换不含该串的副本", kSelftestStmt, static_cast<int>(real), "E-2"}};
                const LedgerEvaluation ev = evaluate_side_effects(mut, copy_joined);
                expect_findings(ev, 1, "S-3 换文件必须恰好红 1 条");
                expect_text(ev, "0 命中", "S-3");
                show_red(ev, "[S-3]");
                show_caught(ev, "[S-3] 换不含该串的副本 " + tmp.filename().string() + "（真落盘、真读回）");
            }
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
    }

    // S-4 相对顺序：按真实先后取两条，再反着登记。
    {
        const size_t pos_a = joined.find(kSelftestStmt);
        const size_t pos_b = joined.find(kSelftestStmt2);
        const size_t real_b = count_sub(joined, kSelftestStmt2);
        ++checks;
        if (pos_a == std::string::npos || pos_b == std::string::npos || pos_a == pos_b || real_b == 0)
            c.bad("selftest", "S-4 顺序变异需要两个不同的真实子串，实测取不到（同步 kSelftestStmt2）");
        else
        {
            const bool a_first = pos_a < pos_b;
            const char *early = a_first ? kSelftestStmt : kSelftestStmt2;
            const char *late = a_first ? kSelftestStmt2 : kSelftestStmt;
            const int early_n = static_cast<int>(a_first ? real : real_b);
            const int late_n = static_cast<int>(a_first ? real_b : real);
            const std::vector<SideEffectEntry> mut = {
                {"SELFTEST", "后出现者登记在前", late, late_n, "E-2"},
                {"SELFTEST", "先出现者登记在后", early, early_n, "E-2"},
            };
            const LedgerEvaluation ev = evaluate_side_effects(mut, joined);
            expect_findings(ev, 1, "S-4 相对顺序倒退必须恰好红 1 条");
            expect_text(ev, "相对顺序倒退", "S-4");
            show_red(ev, "[S-4]");
            show_caught(ev, "[S-4] 两条登记顺序对调");
        }
    }

    // S-5 criteria 白名单：非法判据 ID ⇒ 必须恰好红 1 条（否则 criteria 只是装饰，写错也全绿）。
    {
        const std::vector<SideEffectEntry> mut = {
            {"SELFTEST", "criteria 非法", kSelftestStmt, static_cast<int>(real), "NOT-A-CRITERION"}};
        const LedgerEvaluation ev = evaluate_side_effects(mut, joined);
        expect_findings(ev, 1, "S-5 criteria 非法必须恰好红 1 条");
        expect_text(ev, "NOT-A-CRITERION", "S-5");
        expect_text(ev, "白名单", "S-5");
        show_red(ev, "[S-5]");
        show_caught(ev, "[S-5] criteria=NOT-A-CRITERION");
    }

    // S-6 stmt 唯一性：同一 stmt 被两个候选重复认领 ⇒ 必须恰好红 1 条（L1-dup）。
    //   账本空表时这条判据没有任何真实数据机会触发，必须在这里自证它活着。
    {
        const std::vector<SideEffectEntry> mut = {
            {"SELFTEST-A", "重复认领 1", kSelftestStmt, static_cast<int>(real), "E-2"},
            {"SELFTEST-B", "重复认领 2", kSelftestStmt, static_cast<int>(real), "E-3"}};
        const LedgerEvaluation ev = evaluate_side_effects(mut, joined);
        expect_findings(ev, 1, "S-6 同一 stmt 重复登记必须恰好红 1 条");
        expect_text(ev, "L1-dup", "S-6");
        expect_text(ev, "重复认领", "S-6");
        show_red(ev, "[S-6]");
        show_caught(ev, "[S-6] 同一 stmt 登记两次");
    }

    // S-7 / S-8 行首锚定这一**新分支**的自证（纯函数、不落盘）。两个方向都要钉：
    //   ① 锚定被写成「行内命中直接判死」⇒ 同一块后面还有合法出现时会假红（S-8 会绿变红）；
    //   ② 锚定被去掉（退回普通 find）⇒ 缩进加深照样命中、洞回来（S-7 会红变绿）。
    {
        const std::string inline_only = "        abc\n"; // 8 空格缩进 ⇒ 子串「    abc」只有行内命中
        const std::vector<SideEffectEntry> mut = {{"SELFTEST", "空白开头 needle 只在行内命中", "    abc", 1, "E-2"}};
        const LedgerEvaluation ev = evaluate_side_effects(mut, inline_only);
        expect_findings(ev, 1, "S-7 只有行内命中必须恰好红 1 条");
        expect_text(ev, "另有 1 处只在行内命中", "S-7");
        show_red(ev, "[S-7]");
        show_caught(ev, "[S-7] 空白开头 needle 只在行内命中");
    }
    {
        const std::string noise_then_real = "        abc\n    abc\n"; // 行内噪声 + 后面一处合法行首命中
        const std::vector<SideEffectEntry> mut = {{"SELFTEST", "行内噪声被跳过", "    abc", 1, "E-2"}};
        const LedgerEvaluation ev = evaluate_side_effects(mut, noise_then_real);
        expect_findings(ev, 0, "S-8 行内噪声 + 合法行首命中必须全绿");
        ++checks;
        if (ev.ok_lines.size() != 1)
            c.bad("selftest", "S-8 应打印 1 条 OK，实测 " + std::to_string(ev.ok_lines.size()) + " 条");
        else
            std::printf("    [S-8] %s ⇒ 绿（行内命中被跳过，后面那处行首命中仍被找到）\n", ev.ok_lines[0].c_str());
    }

    std::printf("=== ledger-selftest: %d checks, %d failures ===\n", checks, c.fails);
    if (c.fails == 0)
        std::printf("ALL PASS（9 条自证全部按期望变红：基线绿 / 次数 +1 / 子串不存在 / 换文件 / 顺序对调 / "
                    "criteria 非法 / 同一 stmt 重复 / 只有行内命中 / 行内噪声后仍找到行首命中）\n");
    return c.fails == 0;
}

struct Options
{
    std::string dir;
    bool all = false;
    bool dump_matrix = false;
    bool ledger = false;
    bool ledger_selftest = false;
    bool selfcheck = false;
};

bool run(const Options &opt)
{
    std::printf("=== NgxDecisionsTest ===\n");
    std::printf("源码目录 = %s\n", opt.dir.c_str());
    Ctx c;
    c.note("--- 正对照 ---");
    self_proof(c);
    std::vector<std::string> lines;
    std::string joined;
    std::string raw_joined;
    if (load_header(opt.dir, lines, joined, raw_joined, c))
    {
        c.note("--- L2 洁净扫描（NgxDecisions.h，剥注释后全文件）---");
        scan_l2(lines, joined, c);
        scan_func_list(lines, joined, c);
    }
    c.note("--- 测试内自钉（oracle 字面量 / 阈值）---");
    check_oracle_selfpin(opt.dir, c);
    if (opt.ledger || opt.all)
        run_side_effect_ledger(opt.dir, c);
    const int hdr_cases = run_hdr_matrix(opt.dump_matrix, c);
    const int flags_cases = run_flags_matrix(opt.dump_matrix, c);
    const int retry_cases = run_retry_matrix(opt.dump_matrix, c);
    const int reuse_cases = run_reuse_matrix(opt.dump_matrix, c);
    const int zc_cases = run_zc_matrix(opt.dump_matrix, c);
    const int cases = hdr_cases + flags_cases + retry_cases + reuse_cases + zc_cases;
    // kFuncList 的登记例数 == 全部矩阵实际执行例数。六批候选共用**一张**清单，故只能在总账处比：
    //   A-1 7 + A-3 8 + A-4 120 + A-5 28 + A-6 40 = 203（计划 §F1）。放进单个矩阵里比会把别的
    //   批次的例数当成「清单多登记」。
    int declared = 0;
    for (const FuncEntry &entry : kFuncList)
        declared += entry.cases;
    if (declared != cases)
        c.bad("L2-6", "kFuncList 登记例数（" + std::to_string(declared) + "）!= 全部矩阵实际执行例数（" +
                           std::to_string(cases) + "）：清单与矩阵脱节（大表空转）");
    std::printf("=== cases=%d, failures=%d ===\n", cases, c.fails);
    if (c.fails == 0)
        std::printf("ALL PASS\n");
    return c.fails == 0;
}

void print_usage(const char *argv0)
{
    const char *self = (argv0 != nullptr && argv0[0] != '\0') ? argv0 : "NgxDecisionsTest";
    std::printf("用法：\n");
    std::printf("  %s <源码目录>                L2 洁净扫描 + L2-6 清单 + A-1 7 格 + A-3 8 格 + "
                "A-4 120 格 + A-5 30 格 + A-6 40 格矩阵\n",
                self);
    std::printf("  %s <源码目录> --all          同上 + L1 副作用账本\n", self);
    std::printf("  %s <源码目录> --ledger       L2 + L1 账本（扫 NgxBackend.cpp；A-1 2 条 + A-3 3 条 + "
                "A-4 12 条 + A-5 12 条 + A-6 27 条 = 56 条）\n",
                self);
    std::printf("  %s <源码目录> --ledger-selftest  账本自证：9 条内存/落盘变异\n", self);
    std::printf("  %s <源码目录> --dump-matrix  打印 A-1 7 格 + A-3 8 格 + A-4 120 格 + A-5 30 格 + "
                "A-6 40 格实测值\n",
                self);
    std::printf("  %s --selfcheck <源码目录>    变异自证：43 条（A-1 2 + A-3 4 + A-4 5 + A-5 11 + A-6 21）"
                "必须被各自矩阵/账本抓红\n",
                self);
    std::printf("  %s --help                   打印本说明\n", self);
    std::printf("契约：源码目录必须显式传入（缺参数 ⇒ 本 usage + 退出码 1，不跑判据也不报 cases=0 failures=0）；\n");
    std::printf("  ctest 靠 add_test 传参，缺参数会因退出码 1 直接红；未知参数一律报错，不静默忽略。\n");
    std::printf("  L1 账本与 L2 扫描都是 fail-closed：文件缺失 / 打不开 / 空文件 / 结构锚不唯一或倒序 / 尾锚超限 / R\"( 命中 ⇒ 红。\n");
    std::printf("  L1 源文件身份校验包含 %zu 条有序内容锚及末尾 %zu 行内原文尾锚 —— 截断 / 乱序 / 换错文件都会红。\n",
                kBackendAnchorCount, kTailMaxDistanceFromEof);
    std::printf("  能力边界：内容锚只证明这些关键签名与头尾结构存在且有序，不证明未锚定行未被伪造。\n");
    std::printf("  本文件是宿主测试：无 D3D11 设备、无游戏进程 ⇒ 证据上限 E1，不得据此推断真机行为。\n");
}

} // namespace

int main(int argc, char **argv)
{
    Options opt;
    for (int i = 1; i < argc; ++i)
    {
        const std::string a = (argv[i] != nullptr) ? argv[i] : "";
        if (a == "--all")
            opt.all = true;
        else if (a == "--dump-matrix")
            opt.dump_matrix = true;
        else if (a == "--ledger")
            opt.ledger = true;
        else if (a == "--ledger-selftest")
            opt.ledger_selftest = true;
        else if (a == "--selfcheck")
            opt.selfcheck = true;
        else if (a == "--help" || a == "-h")
        {
            print_usage(argv[0]);
            return 0;
        }
        else if (!a.empty() && a[0] == '-')
        {
            std::printf("FAIL [argv] 未知参数: %s（不静默忽略：拼错的 --al 会变成「什么都没跑」）\n", a.c_str());
            print_usage(argv[0]);
            return 1;
        }
        else if (opt.dir.empty())
            opt.dir = a;
        else
        {
            std::printf("FAIL [argv] 多余的源码目录: %s（本测试只接受一个目录）\n", a.c_str());
            return 1;
        }
    }
    if (opt.dir.empty())
    {
        std::printf("FAIL [argv] 缺少源码目录：缺参数时必须显式失败，不许静默跑 0 个用例报 cases=0 failures=0\n");
        print_usage(argv[0]);
        return 1;
    }
    if (opt.ledger_selftest)
        return run_ledger_selftest(opt.dir) ? 0 : 1;
    if (opt.selfcheck)
        return run_decision_selftest(opt.dir) ? 0 : 1;
    return run(opt) ? 0 : 1;
}
