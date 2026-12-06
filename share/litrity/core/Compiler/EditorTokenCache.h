#pragma once

#include "Compiler/EditorRootSyntax.h"
#include "Compiler/Lexer.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>

namespace litrity
{
// Worker-owned. Only a successful, diagnostic-free lexical pass may populate
// an entry. A verified root syntax copy may use the remaining space in its slot.
class EditorTokenCache
{
    struct StoredToken
    {
        std::uint32_t begin;
        std::uint32_t endAndKind;
    };

    struct Entry
    {
        std::unique_ptr<char[]> bytes;
        std::uint32_t textBytes = 0;
        std::uint32_t tokenCount = 0;
        EditorRootSyntax syntax{};
        SourceId syntaxSource = kInvalidSourceId;
        bool nativeEnabled = false;
        std::size_t pins = 0;
    };

public:
    // One compile holds this source through semantic analysis. Traversing a
    // large dependency graph can otherwise evict its lexical entry and leave
    // the restored AST's string views dangling.
    class RootUse
    {
    public:
        RootUse() = default;
        RootUse(const RootUse&) = delete;
        RootUse& operator=(const RootUse&) = delete;

        ~RootUse()
        {
            if (entry_)
            {
                --entry_->pins;
            }
        }

        void preserve(const Ast& ast, SourceId source, bool nativeEnabled, std::stop_token stop) const noexcept
        {
            if (entry_)
            {
                const auto available = kEntryBytes - entry_->textBytes - entry_->tokenCount * sizeof(StoredToken);
                if (entry_->syntax.capture(ast, available, stop))
                {
                    entry_->syntaxSource = source;
                    entry_->nativeEnabled = nativeEnabled;
                }
            }
        }

    private:
        friend class EditorTokenCache;

        void pin(Entry& entry) noexcept
        {
            ++entry.pins;
            entry_ = &entry;
        }

        Entry* entry_ = nullptr;
    };

    [[nodiscard]] bool restoreRoot(
        std::string_view text, SourceId source, bool nativeEnabled, Ast& ast, RootUse& use, std::stop_token stop)
    {
        if (stop.stop_requested() || text.size() > kEntryBytes)
        {
            return false;
        }

        for (auto& entry : entries_)
        {
            if (entry.syntax && entry.syntaxSource == source && entry.nativeEnabled == nativeEnabled &&
                entry.textBytes == text.size() && std::string_view(entry.bytes.get(), entry.textBytes) == text)
            {
                use.pin(entry);
                entry.syntax.restore(ast, stop);
                return true;
            }
        }
        return false;
    }

    void bindRootText(std::string_view text, std::span<Token> tokens, RootUse& use, std::stop_token stop)
    {
        if (stop.stop_requested() || text.size() > kEntryBytes)
        {
            return;
        }

        for (auto& entry : entries_)
        {
            if (!entry.bytes || entry.textBytes != text.size() ||
                std::string_view(entry.bytes.get(), entry.textBytes) != text)
            {
                continue;
            }
            use.pin(entry);
            // Parser AST text comes from token lexemes. Its SourceManager
            // access only inspects line breaks in trivia and retains no view.
            for (auto& token : tokens)
            {
                if (stop.stop_requested())
                {
                    break;
                }
                token.lexeme = {entry.bytes.get() + token.range.beginOffset, token.range.length()};
            }
            break;
        }
    }

    // A verified project's symbol index can survive an edit inside trivia if
    // every token, byte offset, line break and UTF-16 column is preserved.
    [[nodiscard]] bool preservesTokenLayout(std::string_view before, std::string_view after, std::stop_token stop) const
    {
        if (stop.stop_requested() || before.size() != after.size() || before.size() > kEntryBytes)
        {
            return false;
        }
        if (before == after)
        {
            return true;
        }
        for (const auto& entry : entries_)
        {
            if (!entry.bytes || entry.textBytes != before.size() ||
                std::string_view(entry.bytes.get(), entry.textBytes) != before)
            {
                continue;
            }
            const char* record = entry.bytes.get() + entry.textBytes;
            std::size_t previousEnd = 0;
            for (std::uint32_t i = 0; i < entry.tokenCount; ++i)
            {
                if (stop.stop_requested())
                {
                    return false;
                }
                // Exact bytes between two known token boundaries preserve the whole
                // block, including its comments, line endings and UTF-16 columns.
                constexpr std::uint32_t tokensPerBlock = 64;
                if ((i % tokensPerBlock) == 0 && entry.tokenCount - i >= tokensPerBlock)
                {
                    StoredToken last;
                    std::memcpy(&last, record + (tokensPerBlock - 1) * sizeof(last), sizeof(last));
                    const auto blockEnd = last.endAndKind >> kKindBits;
                    if (before.substr(previousEnd, blockEnd - previousEnd) ==
                        after.substr(previousEnd, blockEnd - previousEnd))
                    {
                        previousEnd = blockEnd;
                        record += tokensPerBlock * sizeof(last);
                        i += tokensPerBlock - 1;
                        continue;
                    }
                }
                StoredToken token;
                std::memcpy(&token, record, sizeof(token));
                record += sizeof(token);
                const auto end = token.endAndKind >> kKindBits;
                for (auto offset = previousEnd; offset < token.begin; ++offset)
                {
                    if ((offset % 4096) < 4 && stop.stop_requested())
                    {
                        return false;
                    }
                    const auto a = before[offset];
                    const auto b = after[offset];
                    // In diagnostic-free source non-ASCII bytes in a token gap
                    // belong to a comment. Equal UTF-8 widths preserve UTF-16
                    // columns and cannot introduce ASCII delimiters or line breaks.
                    if (static_cast<std::uint8_t>(a) >= 0x80)
                    {
                        const auto oldScalar = unicode::decodeUtf8(before, offset);
                        const auto newScalar = unicode::decodeUtf8(after, offset);
                        if (!oldScalar || !newScalar || oldScalar->width != newScalar->width)
                        {
                            return false;
                        }
                        offset += oldScalar->width - 1;
                    }
                    else if (a != b && !(horizontalSpace(a) && horizontalSpace(b)) &&
                             !(asciiLetterOrDigit(a) && asciiLetterOrDigit(b)))
                    {
                        return false;
                    }
                }
                if (before.substr(token.begin, end - token.begin) != after.substr(token.begin, end - token.begin))
                {
                    return false;
                }
                previousEnd = end;
            }
            return previousEnd == before.size();
        }
        return false;
    }

    [[nodiscard]] std::vector<Token>
    tokenize(const SourceManager& sources, SourceId id, DiagnosticSink& diagnostics, std::stop_token stop)
    {
        const auto text = sources.contents(id);
        if (!sources.contains(id))
        {
            diagnostics.error(DiagnosticCode::InternalFailure, {}, "invalid source file identifier");
            return {};
        }
        if (diagnostics.hasErrors() || stop.stop_requested())
        {
            return {};
        }
        const Entry* match = nullptr;
        std::size_t shared = 0;
        bool exact = false;
        for (const auto& entry : entries_)
        {
            if (entry.bytes && entry.textBytes == text.size() &&
                std::string_view(entry.bytes.get(), entry.textBytes) == text)
            {
                match = &entry;
                exact = true;
                break;
            }
        }
        // Prefer the most recent revision. For short prefixes a fresh scan is
        // cheaper than reconstructing records and growing a small token vector.
        constexpr std::size_t minimumPrefix = 64;
        if (!exact && text.size() >= minimumPrefix)
        {
            for (std::size_t age = 1; age <= entries_.size(); ++age)
            {
                const auto& entry = entries_[(next_ + entries_.size() - age) % entries_.size()];
                if (!entry.bytes || entry.textBytes < minimumPrefix ||
                    std::memcmp(entry.bytes.get(), text.data(), minimumPrefix) != 0)
                {
                    continue;
                }
                const auto length = std::min<std::size_t>(text.size(), entry.textBytes);
                const auto* bytes = entry.bytes.get();
                const auto end =
                    std::mismatch(bytes + minimumPrefix, bytes + length, text.data() + minimumPrefix).first;
                shared = static_cast<std::size_t>(end - bytes);
                match = &entry;
                break;
            }
        }
        std::vector<Token> tokens;
        if (match)
        {
            const char* records = match->bytes.get() + match->textBytes;
            const auto readToken = [records](std::uint32_t index)
            {
                StoredToken token;
                std::memcpy(&token, records + index * sizeof(token), sizeof(token));
                return token;
            };
            auto count = match->tokenCount;
            if (!exact)
            {
                // Token ends are ordered. Find the first token that touches the edit.
                std::uint32_t first = 0;
                std::uint32_t last = count;

                while (first < last)
                {
                    const auto mid = first + (last - first) / 2;
                    if ((readToken(mid).endAndKind >> kKindBits) < shared)
                    {
                        first = mid + 1;
                    }
                    else
                    {
                        last = mid;
                    }
                }
                count = first;

                // A matching whitespace byte after a complete token rules out fusion
                // with the edit. Never resume inside trivia or a multiline token.
                while (count != 0)
                {
                    if (stop.stop_requested())
                    {
                        return {};
                    }
                    const auto packed = readToken(count - 1).endAndKind;
                    if (static_cast<TokenKind>(packed & kKindMask) != TokenKind::EndOfFile &&
                        std::string_view(" \t\r\n\v\f").find(text[packed >> kKindBits]) != std::string_view::npos)
                    {
                        break;
                    }
                    --count;
                }
            }

            tokens.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                if (stop.stop_requested())
                {
                    return {};
                }
                const auto token = readToken(i);
                const auto end = token.endAndKind >> kKindBits;
                const auto kind = static_cast<TokenKind>(token.endAndKind & kKindMask);
                tokens.push_back({kind, {id, token.begin, end}, text.substr(token.begin, end - token.begin)});
            }
            if (exact)
            {
                return tokens;
            }
        }
        const auto warnings = diagnostics.warningCount();
        Lexer lexer(sources, id, diagnostics, stop);
        if (diagnostics.hasErrors() || stop.stop_requested())
        {
            return {};
        }
        if (!tokens.empty())
        {
            lexer.offset_ = tokens.back().range.endOffset;
        }
        lexer.appendTokens(tokens);
        if (!diagnostics.hasErrors() && warnings == diagnostics.warningCount() && !stop.stop_requested() &&
            text.size() <= kEntryBytes && tokens.size() <= (kEntryBytes - text.size()) / sizeof(StoredToken))
        {
            // The exact source bytes followed by compact records fit in the checked admission budget.
            // A cache miss must still return the lexical result if optional storage is unavailable.
            const auto byteCount = text.size() + tokens.size() * sizeof(StoredToken);
            Entry fresh{std::unique_ptr<char[]>(new (std::nothrow) char[byteCount]),
                        static_cast<std::uint32_t>(text.size()),
                        static_cast<std::uint32_t>(tokens.size())};
            if (fresh.bytes)
            {
                std::memcpy(fresh.bytes.get(), text.data(), text.size());
                char* record = fresh.bytes.get() + text.size();
                for (const auto& token : tokens)
                {
                    if (stop.stop_requested())
                    {
                        return {};
                    }
                    const StoredToken stored{static_cast<std::uint32_t>(token.range.beginOffset),
                                             (static_cast<std::uint32_t>(token.range.endOffset) << kKindBits) |
                                                 static_cast<std::uint8_t>(token.kind)};
                    // The text prefix has arbitrary length, so records may be unaligned.
                    std::memcpy(record, &stored, sizeof(stored));
                    record += sizeof(stored);
                }
                for (std::size_t attempt = 0; attempt < entries_.size(); ++attempt)
                {
                    const auto slot = next_;
                    next_ = (next_ + 1) % entries_.size();
                    if (entries_[slot].pins == 0)
                    {
                        entries_[slot] = std::move(fresh);
                        break;
                    }
                }
            }
        }
        return tokens;
    }

private:
    static bool horizontalSpace(char value) noexcept
    {
        return value == ' ' || value == '\t';
    }

    static bool asciiLetterOrDigit(char value) noexcept
    {
        return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9');
    }

    // At most one MiB of retained payload plus container/allocator overhead.
    static constexpr std::size_t kEntryBytes = 128 * 1024;
    static constexpr auto kKindBits = std::numeric_limits<std::underlying_type_t<TokenKind>>::digits;
    static constexpr auto kKindMask = (std::uint32_t{1} << kKindBits) - 1;
    static_assert(kEntryBytes <= (std::numeric_limits<std::uint32_t>::max() >> kKindBits));
    std::array<Entry, 8> entries_{};
    std::size_t next_ = 0;
};
} // namespace litrity
