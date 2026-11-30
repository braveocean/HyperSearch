#include "core/pinyin.h"
#include "core/utf8.h"

#include <windows.h>
#include <array>
#include <mutex>

namespace hs {

namespace {

constexpr u32 kCjkStart = 0x4E00u;
constexpr u32 kCjkEnd   = 0x9FA5u;
constexpr u32 kCjkCount = kCjkEnd - kCjkStart + 1;

std::array<char, kCjkCount> g_table{};
std::once_flag g_init_flag;

char gbk_code_to_initial(u16 code) noexcept {
    if (code < 0xB0A1u || code > 0xD7F9u) return 0;
    static constexpr u16 kBounds[23] = {
        0xB0A1, 0xB0C5, 0xB2C1, 0xB4EE, 0xB6EA, 0xB7A2, 0xB8C1, 0xB9FE,
        0xBBF7, 0xBFA6, 0xC0AC, 0xC2E8, 0xC4C3, 0xC5B6, 0xC5BE, 0xC6DA,
        0xC8BB, 0xC8F6, 0xCBFA, 0xCDDA, 0xCEF4, 0xD1B9, 0xD4D1
    };
    static constexpr char kLetters[23] = {
        'a','b','c','d','e','f','g','h',
        'j','k','l','m','n','o','p','q',
        'r','s','t','w','x','y','z'
    };
    for (int i = 22; i >= 0; --i) {
        if (code >= kBounds[i]) return kLetters[i];
    }
    return 0;
}

void build_table() noexcept {
    // Batch convert U+4E00..U+9FA5 using Windows CP936 (GBK) in one fast loop
    wchar_t wch = 0;
    char gbk[4] = {};
    BOOL used_default = FALSE;
    for (u32 cp = kCjkStart; cp <= kCjkEnd; ++cp) {
        wch = static_cast<wchar_t>(cp);
        used_default = FALSE;
        const int n = WideCharToMultiByte(936, 0, &wch, 1, gbk, sizeof(gbk), nullptr, &used_default);
        if (n == 2 && !used_default) {
            const u16 code = (static_cast<u16>(static_cast<u8>(gbk[0])) << 8) |
                             static_cast<u16>(static_cast<u8>(gbk[1]));
            g_table[cp - kCjkStart] = gbk_code_to_initial(code);
        }
    }

    // Add common Level-2 / modern characters frequently found in filenames
    struct Override { u32 cp; char ch; };
    static constexpr Override kOverrides[] = {
        { 0x6E32, 'x' }, // 渲
        { 0x6863, 'd' }, // 档
        { 0x5E27, 'z' }, // 帧
        { 0x5185, 'n' }, // 内
        { 0x6838, 'h' }, // 核
        { 0x7BA1, 'g' }, // 管
        { 0x5E93, 'k' }, // 库
        { 0x7F16, 'b' }, // 编
        { 0x8BD1, 'y' }, // 译
        { 0x955C, 'j' }, // 镜
        { 0x50CF, 'x' }, // 像
        { 0x538B, 'y' }, // 压
        { 0x7F29, 's' }, // 缩
        { 0x8F6F, 'r' }, // 软
        { 0x5DE5, 'g' }, // 工
        { 0x5177, 'j' }, // 具
        { 0x68C0, 'j' }, // 检
        { 0x7D22, 's' }, // 索
        { 0x641C, 's' }, // 搜
        { 0x8D44, 'z' }, // 资
        { 0x6E90, 'y' }, // 源
        { 0x8BBE, 's' }, // 设
        { 0x8BA1, 'j' }, // 计
        { 0x6587, 'w' }, // 文
        { 0x4EF6, 'j' }, // 件
        { 0x7406, 'l' }, // 理
        { 0x65B9, 'f' }, // 方
        { 0x6848, 'a' }, // 案
        { 0x9879, 'x' }, // 项
        { 0x76EE, 'm' }, // 目
        { 0x67B6, 'j' }, // 架
        { 0x6784, 'g' }, // 构
        { 0x6027, 'x' }, // 性
        { 0x80FD, 'n' }, // 能
        { 0x6D4B, 'c' }, // 测
        { 0x8BD5, 's' }, // 试
        { 0x62A5, 'b' }, // 报
        { 0x544A, 'g' }, // 告
        { 0x8868, 'b' }, // 表
        { 0x8D22, 'c' }, // 财
        { 0x52A1, 'w' }, // 务
        { 0x5F00, 'k' }, // 开
        { 0x53D1, 'f' }, // 发
        { 0x65E5, 'r' }, // 日
        { 0x5FD7, 'z' }, // 志
        { 0x5907, 'b' }, // 备
        { 0x4EFD, 'f' }, // 份
        { 0x622A, 'j' }, // 截
        { 0x56FE, 't' }, // 图
        { 0x89C6, 's' }, // 视
        { 0x9891, 'p' }, // 频
        { 0x97F3, 'y' }, // 音
        { 0x7B14, 'b' }, // 笔
        { 0x8BB0, 'j' }, // 记
        { 0x91CD, 'c' }, // 重
        { 0x547D, 'm' }, // 命
        { 0x540D, 'm' }, // 名
        { 0x66F4, 'g' }, // 更
        { 0x65B0, 'x' }, // 新
        { 0x817E, 't' }, // 腾
        { 0x8BAF, 'x' }, // 讯
        { 0x7F51, 'w' }, // 网
        { 0x6613, 'y' }, // 易
        { 0x6E38, 'y' }, // 游
        { 0x620F, 'x' }, // 戏
        { 0x5F15, 'y' }, // 引
        { 0x64CE, 'q' }, // 擎
    };
    for (const auto& ov : kOverrides) {
        if (g_table[ov.cp - kCjkStart] == 0) {
            g_table[ov.cp - kCjkStart] = ov.ch;
        }
    }
}

// Decodes one UTF-8 codepoint starting at s[pos], advances pos.
u32 decode_utf8(std::string_view s, size_t& pos) noexcept {
    const u8 c0 = static_cast<u8>(s[pos]);
    if (c0 < 0x80u) {
        ++pos;
        return c0;
    }
    if ((c0 & 0xE0u) == 0xC0u && pos + 1 < s.size()) {
        const u32 cp = ((c0 & 0x1Fu) << 6) | (static_cast<u8>(s[pos + 1]) & 0x3Fu);
        pos += 2;
        return cp;
    }
    if ((c0 & 0xF0u) == 0xE0u && pos + 2 < s.size()) {
        const u32 cp = ((c0 & 0x0Fu) << 12) |
                       ((static_cast<u8>(s[pos + 1]) & 0x3Fu) << 6) |
                       (static_cast<u8>(s[pos + 2]) & 0x3Fu);
        pos += 3;
        return cp;
    }
    if ((c0 & 0xF8u) == 0xF0u && pos + 3 < s.size()) {
        const u32 cp = ((c0 & 0x07u) << 18) |
                       ((static_cast<u8>(s[pos + 1]) & 0x3Fu) << 12) |
                       ((static_cast<u8>(s[pos + 2]) & 0x3Fu) << 6) |
                       (static_cast<u8>(s[pos + 3]) & 0x3Fu);
        pos += 4;
        return cp;
    }
    ++pos;
    return c0;
}

} // namespace

void init_pinyin_table() noexcept {
    std::call_once(g_init_flag, build_table);
}

char cjk_pinyin_initial(u32 cp) noexcept {
    init_pinyin_table();
    if (cp >= kCjkStart && cp <= kCjkEnd) {
        return g_table[cp - kCjkStart];
    }
    return 0;
}

bool contains_cjk_utf8(std::string_view utf8) noexcept {
    size_t i = 0;
    while (i < utf8.size()) {
        const u8 b = static_cast<u8>(utf8[i]);
        if (b < 0x80u) {
            ++i;
            continue;
        }
        const u32 cp = decode_utf8(utf8, i);
        if (cp >= kCjkStart && cp <= kCjkEnd) return true;
    }
    return false;
}

std::string extract_pinyin_initials(std::string_view utf8) {
    if (!contains_cjk_utf8(utf8)) return {};
    init_pinyin_table();

    std::string out;
    out.reserve(utf8.size());
    size_t i = 0;
    while (i < utf8.size()) {
        const u32 cp = decode_utf8(utf8, i);
        if (cp < 0x80u) {
            out.push_back(ascii_lower(static_cast<char>(cp)));
        } else if (cp >= kCjkStart && cp <= kCjkEnd) {
            const char init = g_table[cp - kCjkStart];
            out.push_back(init ? init : '?');
        } else {
            out.push_back('?');
        }
    }
    return out;
}

MatchSpan find_pinyin_highlight_span(std::string_view utf8_name, std::string_view needle_lower) noexcept {
    if (needle_lower.empty() || !contains_cjk_utf8(utf8_name)) return {};
    init_pinyin_table();

    // Map each initial character back to its UTF-8 byte range [start, end)
    char initials[512];
    u16 byte_starts[512];
    u16 byte_ends[512];
    size_t count = 0;
    size_t pos = 0;
    while (pos < utf8_name.size() && count < 512) {
        const u16 start = static_cast<u16>(pos);
        const u32 cp = decode_utf8(utf8_name, pos);
        const u16 end = static_cast<u16>(pos);
        char ch = '?';
        if (cp < 0x80u) {
            ch = ascii_lower(static_cast<char>(cp));
        } else if (cp >= kCjkStart && cp <= kCjkEnd) {
            const char init = g_table[cp - kCjkStart];
            if (init) ch = init;
        }
        initials[count] = ch;
        byte_starts[count] = start;
        byte_ends[count] = end;
        ++count;
    }

    const std::string_view hay(initials, count);
    const size_t idx = hay.find(needle_lower);
    if (idx == std::string_view::npos) return {};
    const u16 s = byte_starts[idx];
    const u16 e = byte_ends[idx + needle_lower.size() - 1];
    return MatchSpan{ s, static_cast<u16>(e - s) };
}

} // namespace hs
