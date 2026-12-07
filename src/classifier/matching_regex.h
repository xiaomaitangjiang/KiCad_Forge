#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "util/error.h"

namespace kforge::classifier {

// ============================================================
// PCRE2 正则适配层
// 隔离 PCRE2 头文件与 API，上层（type_matching）不直接接触 PCRE2。
//
// 匹配规则：
//   * 原生 PCRE2 语法：支持 lookaround、反向引用等，
//     不做语法转换或黑名单过滤，合法性以 PCRE2 编译结果为准。
//   * 按原始字节匹配：显式长度，允许内嵌 '\0'。
//     UTF-8 文本按字节序列处理，`.` 和字符类都匹配单字节，中文不视为单个字符。
//   * 默认子串搜索（regex_search）：需要全串匹配时在模式里自己写 `^` 和 `$`。
//     启用 PCRE2_DOLLAR_ENDONLY，不启用 multiline / dotall，`^` `$` 只匹配整段输入首尾，
//     `$` 不会在末尾换行符前提前匹配。
//   * 换行按 ANYCRLF 处理：`.` 不匹配 CR / LF；`\R` 沿用 PCRE2 默认行为。
//   * case_sensitive=false 走 PCRE2_CASELESS，只忽略 ASCII 大小写，不管 Unicode。
//
// 限额与错误区分（常量见下方，不开放给用户配置）：
//   * 每次 RegexSession 在所有规则与起点间共享 callout 计数（PCRE2_AUTO_CALLOUT），
//     超限后回调返回负值直接中止匹配（PCRE2 优化会跳过部分 callout）。
//   * 另设运行期 match / depth / heap 与编译期括号嵌套上限。
//   * 只有未命中才返回 NoMatch；超限（LimitExceeded）和引擎报错（EngineError）是独立状态，
//     调用方不要把它们吞成不匹配。
// ============================================================

/// 一次 evaluate 允许消耗的 callout 数（跨全部规则与全部起点累计）。
inline constexpr std::uint64_t kMaxCalloutsPerEvaluation = 100000;
/// PCRE2 解释器自身的限额：内部匹配函数调用次数。
inline constexpr std::uint32_t kRegexMatchLimit = 100000;
/// 回溯深度上限（PCRE2 10.x 的解释器用堆帧，深度不是线程栈深度）。
inline constexpr std::uint32_t kRegexDepthLimit = 256;
/// 单次匹配可用的堆上限，单位 KiB。
inline constexpr std::uint32_t kRegexHeapLimitKib = 1024;
/// 编译期的括号嵌套上限。
inline constexpr std::uint32_t kRegexParensNestLimit = 256;

enum class RegexOutcome :std::uint8_t
{
    Matched,        // 命中
    NoMatch,        // 普通不匹配（只有 PCRE2_ERROR_NOMATCH 会走到这里）
    LimitExceeded,  // callout 预算或解释器限额耗尽：整次匹配被中止
    EngineError,    // 引擎报错（内存、参数、内部错误）：不是不匹配
};

struct RegexMatchResult
{
    RegexOutcome outcome = RegexOutcome::NoMatch;
    /// PCRE2 的负错误码（0 = 没有错误），只在 LimitExceeded / EngineError 时有意义。
    int error_code = 0;
    /// 该次搜索结束时，本会话累计消耗的 callout 数（诊断用，不是精确指令数）。
    std::uint64_t callouts = 0;
    /// 引擎给的人读错误文本；普通不匹配时为空。
    std::string error_message;
};

/// 一条已编译模式：不可变、RAII 释放、可被多个线程同时使用
/// （每次 search 用调用方自己的 RegexSession 与 match data，没有共享可变匹配状态）。
class RegexProgram
{
public:
    RegexProgram();
    ~RegexProgram();
    RegexProgram(RegexProgram&&) noexcept;
    RegexProgram& operator=(RegexProgram&&) noexcept;
    RegexProgram(const RegexProgram&) = delete;
    RegexProgram& operator=(const RegexProgram&) = delete;

    /// 编译一条模式。where 是给人看的定位（要带条目 id），错误消息里会带上它和出错偏移。
    static util::Result<RegexProgram> compile(std::string_view pattern, bool case_sensitive,
                                              const std::string& where);

    bool valid() const;

private:
    friend class RegexSession;
    struct Compiled;
    std::unique_ptr<const Compiled> compiled_;
};

/// 一次 evaluate 的匹配会话：自己的 match context 与自己的 callout 预算。
/// 会话内的计数跨多次 search 累计；不同会话之间不共享任何可变状态，可以并发使用。
class RegexSession
{
public:
    RegexSession();
    ~RegexSession();
    RegexSession(const RegexSession&) = delete;
    RegexSession& operator=(const RegexSession&) = delete;
    RegexSession(RegexSession&&) = delete;
    RegexSession& operator=(RegexSession&&) = delete;

    /// match context 与限额都设置成功才可用；不可用时 search 返回 EngineError。
    bool valid() const;

    /// 开始新样本；保留该线程的匹配缓冲区，重新计算跨规则的预算。
    void reset_budget();

    /// regex_search 语义：不写锚就是从任意起点开始找。text 用显式长度，允许内嵌 NUL。
    RegexMatchResult search(const RegexProgram& program, std::string_view text);

private:
    struct Scratch;
    mutable std::unique_ptr<Scratch> scratch_;
};

}  // namespace kforge::classifier
