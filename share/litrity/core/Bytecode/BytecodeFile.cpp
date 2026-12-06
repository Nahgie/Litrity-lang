#include "Runtime/PhysicalSize.h"
#include "Interop/NativeBindingFailure.h"
#include "Runtime/OperationFailure.h"
#include "Bytecode/BytecodeFile.h"

#include "Bytecode/HostImportEncoding.h"
#include "Bytecode/ConcurrencyEncoding.h"
#include "Bytecode/ValueTypeEncoding.h"
#include "Bytecode/BytecodeLinker.h"
#include "Bytecode/BytecodePublicMetadata.h"
#include "Bytecode/BytecodeVerifier.h"
#include "Runtime/UnicodeCore.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <new>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <cstddef>
#include <cstdint>

namespace litrity
{

std::uint8_t encodedBytecodeInstructionSize(BytecodeOpcode opcode) noexcept
{
    // Every size includes the two-byte record prefix. Operands are packed
    // little-endian with no native padding.
    switch (opcode)
    {
    case BytecodeOpcode::MakeContainer:
        return 18;
    case BytecodeOpcode::ContainerCall:
        return 30;
    case BytecodeOpcode::ReferenceContainerElement:
        return 35;
    case BytecodeOpcode::ContainerCursorBegin:
        return 22;
    case BytecodeOpcode::ContainerCursorNext:
        return 14;
    case BytecodeOpcode::ContainerCursorRead:
        return 22;
    case BytecodeOpcode::ContainerCursorReference:
        return 27;
    case BytecodeOpcode::ContainerCursorEnd:
        return 10;
    case BytecodeOpcode::YieldTask:
        return 2;
    case BytecodeOpcode::GeneratorYield:
    case BytecodeOpcode::GeneratorClose:
    case BytecodeOpcode::OperationScopeEnd:
        return 6;
    case BytecodeOpcode::AwaitOperation:
        return 10;
    case BytecodeOpcode::AwaitAll:
    case BytecodeOpcode::GeneratorNext:
        return 14;
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        return 18;
    case BytecodeOpcode::Jump:
    case BytecodeOpcode::Assert:
    case BytecodeOpcode::Return:
    case BytecodeOpcode::EndValueLifetime:
        return 6;

    case BytecodeOpcode::LoadBool:
        return 7;

    case BytecodeOpcode::LoadChar:
    case BytecodeOpcode::LoadString:
    case BytecodeOpcode::Move:
    case BytecodeOpcode::LoadGlobal:
    case BytecodeOpcode::StoreGlobal:
    case BytecodeOpcode::NegateI32Checked:
    case BytecodeOpcode::BitwiseNotI32:
    case BytecodeOpcode::ConvertIntegerChecked:
    case BytecodeOpcode::ConvertNumericChecked:
    case BytecodeOpcode::ConvertCharChecked:
    case BytecodeOpcode::ScalarToString:
    case BytecodeOpcode::ArrayClear:
    case BytecodeOpcode::MapClear:
    case BytecodeOpcode::NegateFloat:
    case BytecodeOpcode::FloatFloor:
    case BytecodeOpcode::FloatCeil:
    case BytecodeOpcode::FloatTruncate:
    case BytecodeOpcode::FloatRoundTiesToEven:
    case BytecodeOpcode::FloatRoundTiesAwayFromZero:
    case BytecodeOpcode::FloatIsNaN:
    case BytecodeOpcode::FloatIsFinite:
    case BytecodeOpcode::FloatIsInfinity:
    case BytecodeOpcode::StringTrim:
    case BytecodeOpcode::StringTrimStart:
    case BytecodeOpcode::StringTrimEnd:
    case BytecodeOpcode::StringToUpper:
    case BytecodeOpcode::StringToLower:
    case BytecodeOpcode::UnicodeNormalizeNfc:
    case BytecodeOpcode::UnicodeNormalizeNfd:
    case BytecodeOpcode::UnicodeIsNormalizedNfc:
    case BytecodeOpcode::UnicodeIsNormalizedNfd:
    case BytecodeOpcode::MakeStringBytesView:
    case BytecodeOpcode::MakeStringCodepointsView:
    case BytecodeOpcode::MakeStringGraphemesView:
    case BytecodeOpcode::StringViewLength:
    case BytecodeOpcode::NotBool:
    case BytecodeOpcode::JumpIfFalse:
        return 10;

    case BytecodeOpcode::ConcatStrings:
    case BytecodeOpcode::FloatApproxEqual:
    case BytecodeOpcode::LoadI32:
    case BytecodeOpcode::LoadFloat:
    case BytecodeOpcode::AddI32Checked:
    case BytecodeOpcode::SubtractI32Checked:
    case BytecodeOpcode::MultiplyI32Checked:
    case BytecodeOpcode::DivideI32Checked:
    case BytecodeOpcode::RemainderI32Checked:
    case BytecodeOpcode::BitwiseAndI32:
    case BytecodeOpcode::BitwiseOrI32:
    case BytecodeOpcode::BitwiseXorI32:
    case BytecodeOpcode::ShiftLeftChecked:
    case BytecodeOpcode::ShiftRightChecked:
    case BytecodeOpcode::ValidateEnum:
    case BytecodeOpcode::ConvertArray:
    case BytecodeOpcode::ArrayLength:
    case BytecodeOpcode::ArrayCapacity:
    case BytecodeOpcode::ArrayPush:
    case BytecodeOpcode::ArrayPop:
    case BytecodeOpcode::ArrayReserve:
    case BytecodeOpcode::MapLength:
    case BytecodeOpcode::MapRemove:
    case BytecodeOpcode::LoadReference:
    case BytecodeOpcode::StoreReference:
    case BytecodeOpcode::AddFloat:
    case BytecodeOpcode::SubtractFloat:
    case BytecodeOpcode::MultiplyFloat:
    case BytecodeOpcode::DivideFloat:
    case BytecodeOpcode::EqualFloat:
    case BytecodeOpcode::StringFormat:
    case BytecodeOpcode::ConcatString:
    case BytecodeOpcode::StringSplit:
    case BytecodeOpcode::StringContains:
    case BytecodeOpcode::StringStartsWith:
    case BytecodeOpcode::StringEndsWith:
    case BytecodeOpcode::StringViewIndex:
    case BytecodeOpcode::EqualI32:
    case BytecodeOpcode::NotEqualI32:
    case BytecodeOpcode::LessI32:
    case BytecodeOpcode::LessEqualI32:
    case BytecodeOpcode::GreaterI32:
    case BytecodeOpcode::GreaterEqualI32:
    case BytecodeOpcode::LessFloat:
    case BytecodeOpcode::LessEqualFloat:
    case BytecodeOpcode::GreaterFloat:
    case BytecodeOpcode::GreaterEqualFloat:
    case BytecodeOpcode::EqualChar:
    case BytecodeOpcode::NotEqualChar:
    case BytecodeOpcode::LessChar:
    case BytecodeOpcode::LessEqualChar:
    case BytecodeOpcode::GreaterChar:
    case BytecodeOpcode::GreaterEqualChar:
    case BytecodeOpcode::EqualString:
    case BytecodeOpcode::NotEqualString:
    case BytecodeOpcode::LessString:
    case BytecodeOpcode::LessEqualString:
    case BytecodeOpcode::GreaterString:
    case BytecodeOpcode::GreaterEqualString:
    case BytecodeOpcode::EqualBool:
    case BytecodeOpcode::NotEqualBool:
        return 14;

    case BytecodeOpcode::LoadReferenceFieldPath:
    case BytecodeOpcode::LibraryCall:
    case BytecodeOpcode::MakeStruct:
    case BytecodeOpcode::LoadStructField:
    case BytecodeOpcode::StoreStructField:
    case BytecodeOpcode::MakeArray:
    case BytecodeOpcode::LoadArrayElement:
    case BytecodeOpcode::StoreArrayElement:
    case BytecodeOpcode::ArrayRemove:
    case BytecodeOpcode::ArrayResize:
    case BytecodeOpcode::MakeMap:
    case BytecodeOpcode::LoadMapValue:
    case BytecodeOpcode::StoreMapValue:
    case BytecodeOpcode::MapContains:
    case BytecodeOpcode::LoadMapKeyAt:
    case BytecodeOpcode::LoadMapValueAt:
    case BytecodeOpcode::FloatTryFromIntegerExact:
    case BytecodeOpcode::NativeCall:
    case BytecodeOpcode::HostCall:
    case BytecodeOpcode::Call:
    case BytecodeOpcode::StringReplace:
    case BytecodeOpcode::StringReplaceFirst:
    case BytecodeOpcode::StringCodepointNext:
    case BytecodeOpcode::StringGraphemeNext:
    case BytecodeOpcode::StringViewSubstring:
    case BytecodeOpcode::StringViewFind:
    case BytecodeOpcode::StringViewFindLast:
        return 18;

    case BytecodeOpcode::MakeReference:
        return 19;
    case BytecodeOpcode::MapTryGet:
        return 22;
    case BytecodeOpcode::ReferenceArrayElement:
    case BytecodeOpcode::ReferenceStructField:
        return 23;
    }
    return 0;
}

std::uint8_t encodedBytecodeInstructionSize(const BytecodeInstruction& instruction) noexcept
{
    if (!validReferenceRole(instruction.opcode, instruction.referenceRole))
    {
        return 0;
    }
    if (instruction.operation != kInvalidIrOperationId && (instruction.opcode < BytecodeOpcode::CreateOperation ||
                                                           instruction.opcode > BytecodeOpcode::OperationScopeEnd))
    {
        return 0;
    }
    return encodedBytecodeInstructionSize(instruction.opcode);
}

namespace
{

constexpr std::array<std::byte, 4> kMagic{std::byte{'L'}, std::byte{'I'}, std::byte{'T'}, std::byte{'B'}};
constexpr std::uint16_t kHeaderSize = 32;
constexpr std::uint16_t kSectionEntrySize = 32;
constexpr std::uint32_t kRequiredSection = 1U;
constexpr std::uint64_t kSectionAlignment = 8;
constexpr std::uint32_t kCodeEncodingTag = 0x31444f43U; // "COD1" in LE bytes.
constexpr std::uint32_t kCodeHeaderSize = 32;
constexpr std::uint32_t kSourceMapEncodingTag = 0x31435253U; // "SRC1" in LE bytes.
constexpr std::uint32_t kSourceMapHeaderSize = 24;
constexpr std::uint32_t kFieldPathEncodingTag = 0x31545046U; // "FPT1" in LE bytes.
constexpr std::uint32_t kFieldPathHeaderSize = 16;
constexpr std::uint32_t kFieldPathRecordSize = 24;

enum class SectionId : std::uint32_t
{
    Metadata = 1,
    Strings = 2,
    Types = 3,
    Constants = 4,
    Globals = 5,
    Functions = 6,
    Code = 7,
    Imports = 8,
    Exports = 9,
    Debug = 10,
    PublicFunctions = 11,
    NativeBindings = 12,
    HostImports = 13,
    Concurrency = 14,
    FieldPaths = 15,
};

constexpr std::uint16_t kPublicFunctionContractMajorVersion = 1;
constexpr std::uint16_t kPublicFunctionContractMinorVersion = 1;

struct OpcodeEncoding
{
    BytecodeOpcode opcode;
    std::uint8_t encoded;
};

// Explicit wire values are independent of the private enum's declaration order.
constexpr auto kOpcodeEncodings = std::to_array<OpcodeEncoding>({
    {BytecodeOpcode::LoadI32, 1},
    {BytecodeOpcode::LoadBool, 2},
    {BytecodeOpcode::LoadFloat, 3},
    {BytecodeOpcode::LoadChar, 4},
    {BytecodeOpcode::LoadString, 5},
    {BytecodeOpcode::Move, 6},
    {BytecodeOpcode::LoadGlobal, 7},
    {BytecodeOpcode::StoreGlobal, 8},
    {BytecodeOpcode::AddI32Checked, 9},
    {BytecodeOpcode::SubtractI32Checked, 10},
    {BytecodeOpcode::MultiplyI32Checked, 11},
    {BytecodeOpcode::DivideI32Checked, 12},
    {BytecodeOpcode::RemainderI32Checked, 13},
    {BytecodeOpcode::NegateI32Checked, 14},
    {BytecodeOpcode::BitwiseAndI32, 15},
    {BytecodeOpcode::BitwiseOrI32, 16},
    {BytecodeOpcode::BitwiseXorI32, 17},
    {BytecodeOpcode::BitwiseNotI32, 18},
    {BytecodeOpcode::ConvertIntegerChecked, 19},
    {BytecodeOpcode::ConvertNumericChecked, 20},
    {BytecodeOpcode::ConvertCharChecked, 21},
    {BytecodeOpcode::ValidateEnum, 22},
    {BytecodeOpcode::MakeStruct, 23},
    {BytecodeOpcode::LoadStructField, 24},
    {BytecodeOpcode::StoreStructField, 25},
    {BytecodeOpcode::MakeArray, 26},
    {BytecodeOpcode::LoadArrayElement, 27},
    {BytecodeOpcode::StoreArrayElement, 28},
    {BytecodeOpcode::ConvertArray, 29},
    {BytecodeOpcode::ArrayLength, 30},
    {BytecodeOpcode::ArrayCapacity, 31},
    {BytecodeOpcode::ArrayPush, 32},
    {BytecodeOpcode::ArrayPop, 33},
    {BytecodeOpcode::ArrayRemove, 34},
    {BytecodeOpcode::ArrayResize, 35},
    {BytecodeOpcode::ArrayReserve, 36},
    {BytecodeOpcode::ArrayClear, 37},
    {BytecodeOpcode::MakeMap, 38},
    {BytecodeOpcode::LoadMapValue, 39},
    {BytecodeOpcode::StoreMapValue, 40},
    {BytecodeOpcode::MapLength, 41},
    {BytecodeOpcode::MapContains, 42},
    {BytecodeOpcode::MapTryGet, 43},
    {BytecodeOpcode::MapRemove, 44},
    {BytecodeOpcode::MapClear, 45},
    {BytecodeOpcode::LoadMapKeyAt, 46},
    {BytecodeOpcode::LoadMapValueAt, 47},
    {BytecodeOpcode::MakeReference, 48},
    {BytecodeOpcode::LoadReference, 49},
    {BytecodeOpcode::StoreReference, 50},
    {BytecodeOpcode::ReferenceArrayElement, 51},
    {BytecodeOpcode::AddFloat, 52},
    {BytecodeOpcode::SubtractFloat, 53},
    {BytecodeOpcode::MultiplyFloat, 54},
    {BytecodeOpcode::DivideFloat, 55},
    {BytecodeOpcode::NegateFloat, 56},
    {BytecodeOpcode::FloatFloor, 57},
    {BytecodeOpcode::FloatCeil, 58},
    {BytecodeOpcode::FloatTruncate, 59},
    {BytecodeOpcode::FloatRoundTiesToEven, 60},
    {BytecodeOpcode::FloatRoundTiesAwayFromZero, 61},
    {BytecodeOpcode::EqualFloat, 62},
    {BytecodeOpcode::FloatIsNaN, 63},
    {BytecodeOpcode::FloatIsFinite, 64},
    {BytecodeOpcode::FloatIsInfinity, 65},
    {BytecodeOpcode::FloatTryFromIntegerExact, 66},
    {BytecodeOpcode::ConcatString, 67},
    {BytecodeOpcode::StringContains, 68},
    {BytecodeOpcode::StringStartsWith, 69},
    {BytecodeOpcode::StringEndsWith, 70},
    {BytecodeOpcode::StringTrim, 71},
    {BytecodeOpcode::StringTrimStart, 72},
    {BytecodeOpcode::StringTrimEnd, 73},
    {BytecodeOpcode::MakeStringBytesView, 74},
    {BytecodeOpcode::MakeStringCodepointsView, 75},
    {BytecodeOpcode::StringViewLength, 76},
    {BytecodeOpcode::StringViewIndex, 77},
    {BytecodeOpcode::EqualI32, 78},
    {BytecodeOpcode::NotEqualI32, 79},
    {BytecodeOpcode::LessI32, 80},
    {BytecodeOpcode::LessEqualI32, 81},
    {BytecodeOpcode::GreaterI32, 82},
    {BytecodeOpcode::GreaterEqualI32, 83},
    {BytecodeOpcode::LessFloat, 84},
    {BytecodeOpcode::LessEqualFloat, 85},
    {BytecodeOpcode::GreaterFloat, 86},
    {BytecodeOpcode::GreaterEqualFloat, 87},
    {BytecodeOpcode::EqualChar, 88},
    {BytecodeOpcode::NotEqualChar, 89},
    {BytecodeOpcode::LessChar, 90},
    {BytecodeOpcode::LessEqualChar, 91},
    {BytecodeOpcode::GreaterChar, 92},
    {BytecodeOpcode::GreaterEqualChar, 93},
    {BytecodeOpcode::EqualString, 94},
    {BytecodeOpcode::NotEqualString, 95},
    {BytecodeOpcode::LessString, 96},
    {BytecodeOpcode::LessEqualString, 97},
    {BytecodeOpcode::GreaterString, 98},
    {BytecodeOpcode::GreaterEqualString, 99},
    {BytecodeOpcode::EqualBool, 100},
    {BytecodeOpcode::NotEqualBool, 101},
    {BytecodeOpcode::NotBool, 102},
    {BytecodeOpcode::Jump, 103},
    {BytecodeOpcode::JumpIfFalse, 104},
    {BytecodeOpcode::Call, 105},
    {BytecodeOpcode::Assert, 106},
    {BytecodeOpcode::Return, 107},
    {BytecodeOpcode::ShiftLeftChecked, 108},
    {BytecodeOpcode::ShiftRightChecked, 109},
    {BytecodeOpcode::ScalarToString, 110},
    {BytecodeOpcode::ConcatStrings, 111},
    {BytecodeOpcode::StringFormat, 112},
    {BytecodeOpcode::NativeCall, 113},
    {BytecodeOpcode::FloatApproxEqual, 114},
    {BytecodeOpcode::StringReplace, 115},
    {BytecodeOpcode::StringReplaceFirst, 116},
    {BytecodeOpcode::StringCodepointNext, 117},
    {BytecodeOpcode::StringViewSubstring, 118},
    {BytecodeOpcode::StringViewFind, 119},
    {BytecodeOpcode::StringViewFindLast, 120},
    {BytecodeOpcode::StringSplit, 121},
    {BytecodeOpcode::StringToUpper, 122},
    {BytecodeOpcode::StringToLower, 123},
    {BytecodeOpcode::UnicodeNormalizeNfc, 124},
    {BytecodeOpcode::UnicodeNormalizeNfd, 125},
    {BytecodeOpcode::UnicodeIsNormalizedNfc, 126},
    {BytecodeOpcode::UnicodeIsNormalizedNfd, 127},
    {BytecodeOpcode::MakeStringGraphemesView, 128},
    {BytecodeOpcode::StringGraphemeNext, 129},
    {BytecodeOpcode::HostCall, 130},
    {BytecodeOpcode::CreateOperation, 131},
    {BytecodeOpcode::SpawnOperation, 132},
    {BytecodeOpcode::AwaitOperation, 133},
    {BytecodeOpcode::AwaitAll, 134},
    {BytecodeOpcode::YieldTask, 135},
    {BytecodeOpcode::GeneratorCreate, 136},
    {BytecodeOpcode::GeneratorNext, 137},
    {BytecodeOpcode::GeneratorYield, 138},
    {BytecodeOpcode::GeneratorClose, 139},
    {BytecodeOpcode::OperationScopeEnd, 140},
    {BytecodeOpcode::ReferenceStructField, 141},
    {BytecodeOpcode::MakeContainer, 142},
    {BytecodeOpcode::ContainerCall, 143},
    {BytecodeOpcode::ReferenceContainerElement, 144},
    {BytecodeOpcode::ContainerCursorBegin, 145},
    {BytecodeOpcode::ContainerCursorNext, 146},
    {BytecodeOpcode::ContainerCursorRead, 147},
    {BytecodeOpcode::ContainerCursorReference, 148},
    {BytecodeOpcode::ContainerCursorEnd, 149},
    {BytecodeOpcode::EndValueLifetime, 150},
    {BytecodeOpcode::LoadReferenceFieldPath, 151},
    {BytecodeOpcode::LibraryCall, 152},
});

static_assert(
    []() consteval
    {
        std::array<bool, 256> opcodes{};
        std::array<bool, 256> encodings{};
        for (const auto [opcode, encoded] : kOpcodeEncodings)
        {
            const auto index = static_cast<std::uint8_t>(opcode);
            if (encoded == 0 || index == 255 || opcodes[index] || encodings[encoded])
            {
                return false;
            }
            opcodes[index] = true;
            encodings[encoded] = true;
        }
        for (std::uint32_t index = 0; index <= static_cast<std::uint32_t>(BytecodeOpcode::LibraryCall); ++index)
        {
            if (!opcodes[index])
            {
                return false;
            }
        }
        return true;
    }());

constexpr auto kEncodedOpcodes = []() consteval
{
    std::array<std::uint8_t, 256> encodings{};
    for (const auto [opcode, encoded] : kOpcodeEncodings)
    {
        encodings[static_cast<std::uint8_t>(opcode)] = encoded;
    }
    return encodings;
}();

constexpr auto kDecodedOpcodes = []() consteval
{
    std::array<BytecodeOpcode, 256> opcodes{};
    opcodes.fill(static_cast<BytecodeOpcode>(255));
    for (const auto [opcode, encoded] : kOpcodeEncodings)
    {
        opcodes[encoded] = opcode;
    }
    return opcodes;
}();

struct Writer
{
    std::vector<std::byte> bytes;

    void u8(std::uint8_t value)
    {
        bytes.push_back(static_cast<std::byte>(value));
    }

    void u16(std::uint16_t value)
    {
        u8(static_cast<std::uint8_t>(value));
        u8(static_cast<std::uint8_t>(value >> 8U));
    }

    void u32(std::uint32_t value)
    {
        for (std::uint32_t shift = 0; shift < 32; shift += 8)
        {
            u8(static_cast<std::uint8_t>(value >> shift));
        }
    }

    void u64(std::uint64_t value)
    {
        for (std::uint32_t shift = 0; shift < 64; shift += 8)
        {
            u8(static_cast<std::uint8_t>(value >> shift));
        }
    }

    void i64(std::int64_t value)
    {
        u64(std::bit_cast<std::uint64_t>(value));
    }

    void raw(std::span<const std::byte> data)
    {
        bytes.insert(bytes.end(), data.begin(), data.end());
    }

    void text(std::string_view value)
    {
        raw(std::as_bytes(std::span(value.data(), value.size())));
    }

    void zero(std::size_t count)
    {
        bytes.insert(bytes.end(), count, std::byte{0});
    }
};

class Reader
{
public:
    Reader(std::span<const std::byte> bytes, std::uint64_t baseOffset = 0) noexcept
        : bytes_(bytes)
        , baseOffset_(baseOffset)
    {
    }

    [[nodiscard]] bool u8(std::uint8_t& value)
    {
        if (!require(1))
        {
            return false;
        }
        value = std::to_integer<std::uint8_t>(bytes_[position_++]);
        return true;
    }

    [[nodiscard]] bool u16(std::uint16_t& value)
    {
        if (!require(2))
        {
            return false;
        }
        value = static_cast<std::uint16_t>(
            std::to_integer<std::uint8_t>(bytes_[position_]) |
            (static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(bytes_[position_ + 1])) << 8U));
        position_ += 2;
        return true;
    }

    [[nodiscard]] bool u32(std::uint32_t& value)
    {
        if (!require(4))
        {
            return false;
        }
        value = 0;
        for (std::uint32_t index = 0; index < 4; ++index)
        {
            value |= static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(bytes_[position_ + index]))
                     << (index * 8U);
        }
        position_ += 4;
        return true;
    }

    [[nodiscard]] bool u64(std::uint64_t& value)
    {
        if (!require(8))
        {
            return false;
        }
        value = 0;
        for (std::uint32_t index = 0; index < 8; ++index)
        {
            value |= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(bytes_[position_ + index]))
                     << (index * 8U);
        }
        position_ += 8;
        return true;
    }

    [[nodiscard]] bool i64(std::int64_t& value)
    {
        std::uint64_t bits = 0;
        if (!u64(bits))
        {
            return false;
        }
        value = std::bit_cast<std::int64_t>(bits);
        return true;
    }

    [[nodiscard]] bool raw(std::size_t size, std::span<const std::byte>& value)
    {
        if (!require(size))
        {
            return false;
        }
        value = bytes_.subspan(position_, size);
        position_ += size;
        return true;
    }

    [[nodiscard]] bool skip(std::size_t size)
    {
        if (!require(size))
        {
            return false;
        }
        position_ += size;
        return true;
    }

    [[nodiscard]] bool finish(std::string_view what)
    {
        if (position_ == bytes_.size())
        {
            return true;
        }
        return fail(std::string(what) + " has trailing bytes");
    }

    [[nodiscard]] bool fail(std::string message,
                            BytecodeFileErrorKind kind = BytecodeFileErrorKind::ArtifactStructureInvalid)
    {
        if (!failed_)
        {
            failed_ = true;
            error_ = BytecodeFileError{
                .offset = baseOffset_ + position_,
                .message = std::move(message),
                .kind = kind,
            };
        }
        return false;
    }

    [[nodiscard]] const BytecodeFileError& error() const noexcept
    {
        return error_;
    }

    [[nodiscard]] std::size_t position() const noexcept
    {
        return position_;
    }

    [[nodiscard]] std::size_t remaining() const noexcept
    {
        return bytes_.size() - position_;
    }

private:
    [[nodiscard]] bool require(std::size_t count)
    {
        if (count <= bytes_.size() - position_)
        {
            return true;
        }
        return fail("unexpected end of bytecode data");
    }

    std::span<const std::byte> bytes_;
    std::size_t position_ = 0;
    std::uint64_t baseOffset_ = 0;
    bool failed_ = false;
    BytecodeFileError error_;
};

struct Section
{
    SectionId id = SectionId::Metadata;
    std::uint32_t flags = kRequiredSection;
    std::vector<std::byte> bytes;
    std::uint64_t offset = 0;
};

struct SectionView
{
    std::uint32_t id = 0;
    std::uint32_t flags = 0;
    std::uint64_t offset = 0;
    std::span<const std::byte> bytes;
};

[[nodiscard]] BytecodeFileError makeError(std::uint64_t offset,
                                          std::string message,
                                          BytecodeFileErrorKind kind = BytecodeFileErrorKind::ArtifactStructureInvalid)
{
    return BytecodeFileError{
        .offset = offset,
        .message = std::move(message),
        .kind = kind,
    };
}

[[nodiscard]] BytecodeFileError exceptionFallbackError(BytecodeFileErrorKind kind) noexcept
{
    BytecodeFileError error;
    error.kind = kind;
    return error;
}

[[nodiscard]] BytecodeFileErrorKind fileErrorKind(BytecodeVerificationErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeVerificationErrorKind::InvalidBytecode:
        return BytecodeFileErrorKind::BytecodeVerificationFailed;
    case BytecodeVerificationErrorKind::ResourceLimitExceeded:
        return BytecodeFileErrorKind::ResourceLimitExceeded;
    case BytecodeVerificationErrorKind::OutOfMemory:
        return BytecodeFileErrorKind::OutOfMemory;
    case BytecodeVerificationErrorKind::InternalFailure:
        return BytecodeFileErrorKind::InternalFailure;
    }
    return BytecodeFileErrorKind::InternalFailure;
}

[[nodiscard]] BytecodeFileErrorKind fileErrorKind(BytecodeLinkErrorKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkErrorKind::ValidationFailed:
        return BytecodeFileErrorKind::BytecodeVerificationFailed;
    case BytecodeLinkErrorKind::ResourceLimitExceeded:
        return BytecodeFileErrorKind::ResourceLimitExceeded;
    case BytecodeLinkErrorKind::OutOfMemory:
        return BytecodeFileErrorKind::OutOfMemory;
    case BytecodeLinkErrorKind::InternalFailure:
        return BytecodeFileErrorKind::InternalFailure;
    }
    return BytecodeFileErrorKind::InternalFailure;
}

[[nodiscard]] bool fitsU32(std::size_t value) noexcept
{
    return value <= std::numeric_limits<std::uint32_t>::max();
}

[[nodiscard]] bool checkedAdd(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept
{
    if (right > std::numeric_limits<std::uint64_t>::max() - left)
    {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] bool checkedMultiply(std::uint64_t left, std::uint64_t right, std::uint64_t& result) noexcept
{
    if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left)
    {
        return false;
    }
    result = left * right;
    return true;
}

[[nodiscard]] bool checkedAlignUp(std::uint64_t value, std::uint64_t alignment, std::uint64_t& result) noexcept
{
    const std::uint64_t remainder = value % alignment;
    if (remainder == 0)
    {
        result = value;
        return true;
    }
    return checkedAdd(value, alignment - remainder, result);
}

[[nodiscard]] std::uint32_t crc32c(std::span<const std::byte> bytes) noexcept
{
    // Row n is the CRC contribution of a byte followed by n zero bytes.
    static constexpr auto tables = []() consteval
    {
        std::array<std::array<std::uint32_t, 256>, 8> entries{};
        for (std::uint32_t index = 0; index < entries[0].size(); ++index)
        {
            auto value = index;
            for (std::uint32_t bit = 0; bit < 8; ++bit)
            {
                value = (value >> 1U) ^ (0x82f63b78U & (0U - (value & 1U)));
            }
            entries[0][index] = value;
        }
        for (std::size_t row = 1; row < entries.size(); ++row)
        {
            for (std::size_t index = 0; index < entries[row].size(); ++index)
            {
                const auto previous = entries[row - 1][index];
                entries[row][index] = (previous >> 8U) ^ entries[0][static_cast<std::uint8_t>(previous)];
            }
        }
        return entries;
    }();
    std::uint32_t crc = 0xffffffffU;
    while (bytes.size() >= 8)
    {
        // Byte loads permit arbitrary section alignment and host byte order.
        const auto* data = bytes.data();
        crc = tables[7][static_cast<std::uint8_t>(crc ^ std::to_integer<unsigned>(data[0]))] ^
              tables[6][static_cast<std::uint8_t>((crc >> 8U) ^ std::to_integer<unsigned>(data[1]))] ^
              tables[5][static_cast<std::uint8_t>((crc >> 16U) ^ std::to_integer<unsigned>(data[2]))] ^
              tables[4][static_cast<std::uint8_t>((crc >> 24U) ^ std::to_integer<unsigned>(data[3]))] ^
              tables[3][std::to_integer<std::uint8_t>(data[4])] ^ tables[2][std::to_integer<std::uint8_t>(data[5])] ^
              tables[1][std::to_integer<std::uint8_t>(data[6])] ^ tables[0][std::to_integer<std::uint8_t>(data[7])];
        bytes = bytes.subspan(8);
    }
    for (const std::byte value : bytes)
    {
        const auto index = static_cast<std::uint8_t>(crc ^ std::to_integer<std::uint8_t>(value));
        crc = (crc >> 8U) ^ tables[0][index];
    }
    return ~crc;
}

[[nodiscard]] std::uint32_t encodeValueType(ValueType type) noexcept
{
    return encodeBytecodeValueType(type);
}

[[nodiscard]] bool decodeValueType(std::uint32_t encoded, ValueType& type) noexcept
{
    return decodeBytecodeValueType(encoded, type);
}

[[nodiscard]] constexpr std::uint8_t encodeOpcode(BytecodeOpcode opcode) noexcept
{
    return kEncodedOpcodes[static_cast<std::uint8_t>(opcode)];
}

[[nodiscard]] constexpr bool decodeOpcode(std::uint8_t encoded, BytecodeOpcode& opcode) noexcept
{
    const auto decoded = kDecodedOpcodes[encoded];
    if (decoded == static_cast<BytecodeOpcode>(255))
    {
        return false;
    }
    opcode = decoded;
    return true;
}

static_assert(
    []() consteval
    {
        for (const auto [opcode, encoded] : kOpcodeEncodings)
        {
            auto decoded = static_cast<BytecodeOpcode>(255);
            if (encodeOpcode(opcode) != encoded || !decodeOpcode(encoded, decoded) || decoded != opcode)
            {
                return false;
            }
        }
        for (std::uint32_t encoded = 0; encoded != 256; ++encoded)
        {
            auto decoded = BytecodeOpcode::LoadBool;
            const bool valid = decodeOpcode(static_cast<std::uint8_t>(encoded), decoded);
            if (valid ? encodeOpcode(decoded) != encoded : decoded != BytecodeOpcode::LoadBool)
            {
                return false;
            }
        }
        return encodeOpcode(static_cast<BytecodeOpcode>(255)) == 0;
    }());

[[nodiscard]] std::expected<void, BytecodeFileError>
writeCompactInstruction(Writer& writer, const BytecodeProgram& program, const BytecodeInstruction& instruction)
{
    const std::uint8_t recordSize = encodedBytecodeInstructionSize(instruction);
    const std::uint8_t opcode = encodeOpcode(instruction.opcode);
    if (recordSize == 0 || opcode == 0)
    {
        return std::unexpected(
            makeError(0, "instruction has no COD1 opcode encoding", BytecodeFileErrorKind::ArtifactUnsupported));
    }
    const std::size_t recordBegin = writer.bytes.size();
    writer.u8(recordSize);
    writer.u8(opcode);
    if (isReferenceDefinition(instruction.opcode))
    {
        writer.u8(static_cast<std::uint8_t>(instruction.referenceRole));
    }

    const auto resultFirst = [&]()
    {
        writer.u32(instruction.result);
        writer.u32(instruction.first);
    };
    const auto resultFirstSecond = [&]()
    {
        resultFirst();
        writer.u32(instruction.second);
    };

    switch (instruction.opcode)
    {
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        writer.u32(instruction.operation);
        writer.u32(instruction.callee);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::AwaitOperation:
        writer.u32(instruction.operation);
        writer.u32(instruction.result);
        break;
    case BytecodeOpcode::AwaitAll:
        writer.u32(instruction.result);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::YieldTask:
        break;
    case BytecodeOpcode::GeneratorNext:
        writer.u32(instruction.operation);
        writer.u32(instruction.result);
        writer.u32(instruction.first);
        break;
    case BytecodeOpcode::GeneratorYield:
        writer.u32(instruction.first);
        break;
    case BytecodeOpcode::GeneratorClose:
    case BytecodeOpcode::OperationScopeEnd:
        writer.u32(instruction.operation);
        break;
    case BytecodeOpcode::LoadI32:
    {
        if (instruction.result >= program.registerTypes.size())
        {
            return std::unexpected(makeError(0, "LoadI32 destination has no StoredType"));
        }
        const ValueType destination = program.registerTypes[instruction.result];
        if (!isIntegerType(destination))
        {
            return std::unexpected(makeError(0, "LoadI32 destination StoredType is not an integer"));
        }
        writer.u32(instruction.result);
        writer.u64(isSignedIntegerType(destination) ? std::bit_cast<std::uint64_t>(instruction.immediate)
                                                    : instruction.unsignedImmediate);
        break;
    }
    case BytecodeOpcode::LoadBool:
        writer.u32(instruction.result);
        writer.u8(static_cast<std::uint8_t>(instruction.immediate));
        break;
    case BytecodeOpcode::LoadFloat:
        writer.u32(instruction.result);
        writer.u64(std::bit_cast<std::uint64_t>(instruction.floatImmediate));
        break;
    case BytecodeOpcode::LoadChar:
        writer.u32(instruction.result);
        writer.u32(static_cast<std::uint32_t>(instruction.unsignedImmediate));
        break;
    case BytecodeOpcode::LoadString:
        writer.u32(instruction.result);
        writer.u32(instruction.stringConstant);
        break;
    case BytecodeOpcode::Move:
    case BytecodeOpcode::NegateI32Checked:
    case BytecodeOpcode::BitwiseNotI32:
    case BytecodeOpcode::ConvertIntegerChecked:
    case BytecodeOpcode::ConvertNumericChecked:
    case BytecodeOpcode::ConvertCharChecked:
    case BytecodeOpcode::ScalarToString:
    case BytecodeOpcode::NegateFloat:
    case BytecodeOpcode::FloatFloor:
    case BytecodeOpcode::FloatCeil:
    case BytecodeOpcode::FloatTruncate:
    case BytecodeOpcode::FloatRoundTiesToEven:
    case BytecodeOpcode::FloatRoundTiesAwayFromZero:
    case BytecodeOpcode::FloatIsNaN:
    case BytecodeOpcode::FloatIsFinite:
    case BytecodeOpcode::FloatIsInfinity:
    case BytecodeOpcode::StringTrim:
    case BytecodeOpcode::StringTrimStart:
    case BytecodeOpcode::StringTrimEnd:
    case BytecodeOpcode::StringToUpper:
    case BytecodeOpcode::StringToLower:
    case BytecodeOpcode::UnicodeNormalizeNfc:
    case BytecodeOpcode::UnicodeNormalizeNfd:
    case BytecodeOpcode::UnicodeIsNormalizedNfc:
    case BytecodeOpcode::UnicodeIsNormalizedNfd:
    case BytecodeOpcode::MakeStringBytesView:
    case BytecodeOpcode::MakeStringCodepointsView:
    case BytecodeOpcode::MakeStringGraphemesView:
    case BytecodeOpcode::StringViewLength:
    case BytecodeOpcode::NotBool:
        resultFirst();
        break;
    case BytecodeOpcode::LoadGlobal:
        writer.u32(instruction.result);
        writer.u32(instruction.global);
        break;
    case BytecodeOpcode::StoreGlobal:
        writer.u32(instruction.first);
        writer.u32(instruction.global);
        break;
    case BytecodeOpcode::AddI32Checked:
    case BytecodeOpcode::SubtractI32Checked:
    case BytecodeOpcode::MultiplyI32Checked:
    case BytecodeOpcode::DivideI32Checked:
    case BytecodeOpcode::RemainderI32Checked:
    case BytecodeOpcode::BitwiseAndI32:
    case BytecodeOpcode::BitwiseOrI32:
    case BytecodeOpcode::BitwiseXorI32:
    case BytecodeOpcode::ShiftLeftChecked:
    case BytecodeOpcode::ShiftRightChecked:
    case BytecodeOpcode::AddFloat:
    case BytecodeOpcode::SubtractFloat:
    case BytecodeOpcode::MultiplyFloat:
    case BytecodeOpcode::DivideFloat:
    case BytecodeOpcode::EqualFloat:
    case BytecodeOpcode::StringFormat:
    case BytecodeOpcode::ConcatString:
    case BytecodeOpcode::StringSplit:
    case BytecodeOpcode::StringContains:
    case BytecodeOpcode::StringStartsWith:
    case BytecodeOpcode::StringEndsWith:
    case BytecodeOpcode::StringViewIndex:
    case BytecodeOpcode::EqualI32:
    case BytecodeOpcode::NotEqualI32:
    case BytecodeOpcode::LessI32:
    case BytecodeOpcode::LessEqualI32:
    case BytecodeOpcode::GreaterI32:
    case BytecodeOpcode::GreaterEqualI32:
    case BytecodeOpcode::LessFloat:
    case BytecodeOpcode::LessEqualFloat:
    case BytecodeOpcode::GreaterFloat:
    case BytecodeOpcode::GreaterEqualFloat:
    case BytecodeOpcode::EqualChar:
    case BytecodeOpcode::NotEqualChar:
    case BytecodeOpcode::LessChar:
    case BytecodeOpcode::LessEqualChar:
    case BytecodeOpcode::GreaterChar:
    case BytecodeOpcode::GreaterEqualChar:
    case BytecodeOpcode::EqualString:
    case BytecodeOpcode::NotEqualString:
    case BytecodeOpcode::LessString:
    case BytecodeOpcode::LessEqualString:
    case BytecodeOpcode::GreaterString:
    case BytecodeOpcode::GreaterEqualString:
    case BytecodeOpcode::EqualBool:
    case BytecodeOpcode::NotEqualBool:
        resultFirstSecond();
        break;
    case BytecodeOpcode::ValidateEnum:
        resultFirst();
        writer.u32(instruction.enumType);
        break;
    case BytecodeOpcode::ConcatStrings:
    case BytecodeOpcode::FloatApproxEqual:
        writer.u32(instruction.result);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::LibraryCall:
        writer.u32(instruction.result);
        writer.u32(instruction.fieldIndex);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::MakeStruct:
        writer.u32(instruction.result);
        writer.u32(instruction.structType);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::LoadStructField:
        resultFirst();
        writer.u32(instruction.structType);
        writer.u32(instruction.fieldIndex);
        break;
    case BytecodeOpcode::StoreStructField:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.structType);
        writer.u32(instruction.fieldIndex);
        break;
    case BytecodeOpcode::MakeArray:
        writer.u32(instruction.result);
        writer.u32(instruction.arrayType);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::LoadArrayElement:
        resultFirstSecond();
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::StoreArrayElement:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.result);
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ConvertArray:
    case BytecodeOpcode::ArrayLength:
    case BytecodeOpcode::ArrayCapacity:
        resultFirst();
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ArrayPush:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ArrayPop:
        resultFirst();
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ArrayRemove:
        resultFirstSecond();
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ArrayResize:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.third);
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ArrayReserve:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::ArrayClear:
        writer.u32(instruction.first);
        writer.u32(instruction.arrayType);
        break;
    case BytecodeOpcode::MakeContainer:
        writer.u32(instruction.result);
        writer.u32(instruction.containerType);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::ContainerCall:
        resultFirst();
        writer.u32(instruction.containerType);
        writer.u64(instruction.unsignedImmediate);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::ReferenceContainerElement:
        resultFirstSecond();
        writer.u32(instruction.third);
        writer.u32(instruction.containerType);
        writer.u32(instruction.referenceType);
        writer.i64(instruction.immediate);
        break;
    case BytecodeOpcode::ContainerCursorBegin:
    case BytecodeOpcode::ContainerCursorRead:
        resultFirst();
        writer.u32(instruction.containerType);
        writer.i64(instruction.immediate);
        break;
    case BytecodeOpcode::ContainerCursorNext:
        resultFirst();
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::ContainerCursorReference:
        resultFirst();
        writer.u32(instruction.containerType);
        writer.u32(instruction.referenceType);
        writer.i64(instruction.immediate);
        break;
    case BytecodeOpcode::ContainerCursorEnd:
        writer.u32(instruction.first);
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::EndValueLifetime:
        writer.u32(instruction.first);
        break;
    case BytecodeOpcode::MakeMap:
        writer.u32(instruction.result);
        writer.u32(instruction.containerType);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::LoadMapValue:
    case BytecodeOpcode::MapContains:
    case BytecodeOpcode::LoadMapKeyAt:
    case BytecodeOpcode::LoadMapValueAt:
        resultFirstSecond();
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::StoreMapValue:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.result);
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::MapLength:
        resultFirst();
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::MapTryGet:
        resultFirstSecond();
        writer.u32(instruction.third);
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::MapRemove:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::MapClear:
        writer.u32(instruction.first);
        writer.u32(instruction.containerType);
        break;
    case BytecodeOpcode::MakeReference:
        resultFirst();
        writer.u32(instruction.global);
        writer.u32(instruction.referenceType);
        break;
    case BytecodeOpcode::LoadReferenceFieldPath:
        resultFirst();
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::LoadReference:
        resultFirst();
        writer.u32(instruction.referenceType);
        break;
    case BytecodeOpcode::StoreReference:
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.referenceType);
        break;
    case BytecodeOpcode::ReferenceStructField:
        resultFirst();
        writer.u32(instruction.structType);
        writer.u32(instruction.fieldIndex);
        writer.u32(instruction.referenceType);
        break;
    case BytecodeOpcode::ReferenceArrayElement:
        resultFirstSecond();
        writer.u32(instruction.arrayType);
        writer.u32(instruction.referenceType);
        break;
    case BytecodeOpcode::FloatTryFromIntegerExact:
        resultFirstSecond();
        writer.u32(instruction.referenceType);
        break;
    case BytecodeOpcode::Jump:
        writer.u32(static_cast<std::uint32_t>(instruction.target));
        break;
    case BytecodeOpcode::JumpIfFalse:
        writer.u32(instruction.first);
        writer.u32(static_cast<std::uint32_t>(instruction.target));
        break;
    case BytecodeOpcode::StringReplace:
    case BytecodeOpcode::StringReplaceFirst:
    case BytecodeOpcode::StringCodepointNext:
    case BytecodeOpcode::StringGraphemeNext:
    case BytecodeOpcode::StringViewSubstring:
    case BytecodeOpcode::StringViewFind:
    case BytecodeOpcode::StringViewFindLast:
        writer.u32(instruction.result);
        writer.u32(instruction.first);
        writer.u32(instruction.second);
        writer.u32(instruction.third);
        break;
    case BytecodeOpcode::NativeCall:
    case BytecodeOpcode::HostCall:
    case BytecodeOpcode::Call:
        writer.u32(instruction.result);
        writer.u32(instruction.callee);
        writer.u32(instruction.argumentOffset);
        writer.u32(instruction.argumentCount);
        break;
    case BytecodeOpcode::Assert:
    case BytecodeOpcode::Return:
        writer.u32(instruction.first);
        break;
    }

    if (writer.bytes.size() - recordBegin != recordSize)
    {
        return std::unexpected(makeError(0,
                                         "COD1 serializer disagrees with the exact instruction-size table",
                                         BytecodeFileErrorKind::InternalFailure));
    }
    return {};
}

[[nodiscard]] bool readCompactInstructionPayload(Reader& reader, BytecodeInstruction& instruction)
{
    if (isReferenceDefinition(instruction.opcode))
    {
        std::uint8_t role = 0;
        if (!reader.u8(role))
        {
            return false;
        }
        instruction.referenceRole = static_cast<ReferenceRole>(role);
        if (!validReferenceRole(instruction.opcode, instruction.referenceRole))
        {
            return reader.fail("unknown reference role", BytecodeFileErrorKind::ArtifactUnsupported);
        }
    }
    const auto resultFirst = [&]()
    {
        return reader.u32(instruction.result) && reader.u32(instruction.first);
    };
    const auto resultFirstSecond = [&]()
    {
        return resultFirst() && reader.u32(instruction.second);
    };

    const auto operation = [&]()
    {
        return reader.u64(instruction.unsignedImmediate) &&
               (isValidContainerOperation(instruction.unsignedImmediate) ||
                reader.fail("unknown container operation", BytecodeFileErrorKind::ArtifactUnsupported));
    };
    const auto selector = [&](std::int64_t maximum)
    {
        return reader.i64(instruction.immediate) &&
               ((instruction.immediate >= 0 && instruction.immediate <= maximum) ||
                reader.fail("unknown container selector", BytecodeFileErrorKind::ArtifactUnsupported));
    };

    switch (instruction.opcode)
    {
    case BytecodeOpcode::CreateOperation:
    case BytecodeOpcode::SpawnOperation:
    case BytecodeOpcode::GeneratorCreate:
        return reader.u32(instruction.operation) && reader.u32(instruction.callee) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::AwaitOperation:
        return reader.u32(instruction.operation) && reader.u32(instruction.result);
    case BytecodeOpcode::AwaitAll:
        return reader.u32(instruction.result) && reader.u32(instruction.argumentOffset) &&
               reader.u32(instruction.argumentCount);
    case BytecodeOpcode::YieldTask:
        return true;
    case BytecodeOpcode::GeneratorNext:
        return reader.u32(instruction.operation) && reader.u32(instruction.result) && reader.u32(instruction.first);
    case BytecodeOpcode::GeneratorYield:
        return reader.u32(instruction.first);
    case BytecodeOpcode::GeneratorClose:
    case BytecodeOpcode::OperationScopeEnd:
        return reader.u32(instruction.operation);
    case BytecodeOpcode::LoadI32:
    {
        std::uint64_t bits = 0;
        if (!reader.u32(instruction.result) || !reader.u64(bits))
        {
            return false;
        }
        instruction.immediate = std::bit_cast<std::int64_t>(bits);
        instruction.unsignedImmediate = bits;
        return true;
    }
    case BytecodeOpcode::LoadBool:
    {
        std::uint8_t value = 0;
        if (!reader.u32(instruction.result) || !reader.u8(value))
        {
            return false;
        }
        if (value > 1)
        {
            return reader.fail("LoadBool uses a non-canonical Boolean byte");
        }
        instruction.immediate = value;
        return true;
    }
    case BytecodeOpcode::LoadFloat:
    {
        std::uint64_t bits = 0;
        if (!reader.u32(instruction.result) || !reader.u64(bits))
        {
            return false;
        }
        instruction.floatImmediate = std::bit_cast<double>(bits);
        return true;
    }
    case BytecodeOpcode::LoadChar:
    {
        std::uint32_t value = 0;
        if (!reader.u32(instruction.result) || !reader.u32(value))
        {
            return false;
        }
        instruction.unsignedImmediate = value;
        return true;
    }
    case BytecodeOpcode::LoadString:
        return reader.u32(instruction.result) && reader.u32(instruction.stringConstant);
    case BytecodeOpcode::Move:
    case BytecodeOpcode::NegateI32Checked:
    case BytecodeOpcode::BitwiseNotI32:
    case BytecodeOpcode::ConvertIntegerChecked:
    case BytecodeOpcode::ConvertNumericChecked:
    case BytecodeOpcode::ConvertCharChecked:
    case BytecodeOpcode::ScalarToString:
    case BytecodeOpcode::NegateFloat:
    case BytecodeOpcode::FloatFloor:
    case BytecodeOpcode::FloatCeil:
    case BytecodeOpcode::FloatTruncate:
    case BytecodeOpcode::FloatRoundTiesToEven:
    case BytecodeOpcode::FloatRoundTiesAwayFromZero:
    case BytecodeOpcode::FloatIsNaN:
    case BytecodeOpcode::FloatIsFinite:
    case BytecodeOpcode::FloatIsInfinity:
    case BytecodeOpcode::StringTrim:
    case BytecodeOpcode::StringTrimStart:
    case BytecodeOpcode::StringTrimEnd:
    case BytecodeOpcode::StringToUpper:
    case BytecodeOpcode::StringToLower:
    case BytecodeOpcode::UnicodeNormalizeNfc:
    case BytecodeOpcode::UnicodeNormalizeNfd:
    case BytecodeOpcode::UnicodeIsNormalizedNfc:
    case BytecodeOpcode::UnicodeIsNormalizedNfd:
    case BytecodeOpcode::MakeStringBytesView:
    case BytecodeOpcode::MakeStringCodepointsView:
    case BytecodeOpcode::MakeStringGraphemesView:
    case BytecodeOpcode::StringViewLength:
    case BytecodeOpcode::NotBool:
        return resultFirst();
    case BytecodeOpcode::LoadGlobal:
        return reader.u32(instruction.result) && reader.u32(instruction.global);
    case BytecodeOpcode::StoreGlobal:
        return reader.u32(instruction.first) && reader.u32(instruction.global);
    case BytecodeOpcode::AddI32Checked:
    case BytecodeOpcode::SubtractI32Checked:
    case BytecodeOpcode::MultiplyI32Checked:
    case BytecodeOpcode::DivideI32Checked:
    case BytecodeOpcode::RemainderI32Checked:
    case BytecodeOpcode::BitwiseAndI32:
    case BytecodeOpcode::BitwiseOrI32:
    case BytecodeOpcode::BitwiseXorI32:
    case BytecodeOpcode::ShiftLeftChecked:
    case BytecodeOpcode::ShiftRightChecked:
    case BytecodeOpcode::AddFloat:
    case BytecodeOpcode::SubtractFloat:
    case BytecodeOpcode::MultiplyFloat:
    case BytecodeOpcode::DivideFloat:
    case BytecodeOpcode::EqualFloat:
    case BytecodeOpcode::StringFormat:
    case BytecodeOpcode::ConcatString:
    case BytecodeOpcode::StringSplit:
    case BytecodeOpcode::StringContains:
    case BytecodeOpcode::StringStartsWith:
    case BytecodeOpcode::StringEndsWith:
    case BytecodeOpcode::StringViewIndex:
    case BytecodeOpcode::EqualI32:
    case BytecodeOpcode::NotEqualI32:
    case BytecodeOpcode::LessI32:
    case BytecodeOpcode::LessEqualI32:
    case BytecodeOpcode::GreaterI32:
    case BytecodeOpcode::GreaterEqualI32:
    case BytecodeOpcode::LessFloat:
    case BytecodeOpcode::LessEqualFloat:
    case BytecodeOpcode::GreaterFloat:
    case BytecodeOpcode::GreaterEqualFloat:
    case BytecodeOpcode::EqualChar:
    case BytecodeOpcode::NotEqualChar:
    case BytecodeOpcode::LessChar:
    case BytecodeOpcode::LessEqualChar:
    case BytecodeOpcode::GreaterChar:
    case BytecodeOpcode::GreaterEqualChar:
    case BytecodeOpcode::EqualString:
    case BytecodeOpcode::NotEqualString:
    case BytecodeOpcode::LessString:
    case BytecodeOpcode::LessEqualString:
    case BytecodeOpcode::GreaterString:
    case BytecodeOpcode::GreaterEqualString:
    case BytecodeOpcode::EqualBool:
    case BytecodeOpcode::NotEqualBool:
        return resultFirstSecond();
    case BytecodeOpcode::ValidateEnum:
        return resultFirst() && reader.u32(instruction.enumType);
    case BytecodeOpcode::ConcatStrings:
    case BytecodeOpcode::FloatApproxEqual:
        return reader.u32(instruction.result) && reader.u32(instruction.argumentOffset) &&
               reader.u32(instruction.argumentCount);
    case BytecodeOpcode::LibraryCall:
        return reader.u32(instruction.result) && reader.u32(instruction.fieldIndex) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::MakeStruct:
        return reader.u32(instruction.result) && reader.u32(instruction.structType) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::LoadStructField:
        return resultFirst() && reader.u32(instruction.structType) && reader.u32(instruction.fieldIndex);
    case BytecodeOpcode::StoreStructField:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.structType) &&
               reader.u32(instruction.fieldIndex);
    case BytecodeOpcode::MakeArray:
        return reader.u32(instruction.result) && reader.u32(instruction.arrayType) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::LoadArrayElement:
        return resultFirstSecond() && reader.u32(instruction.arrayType);
    case BytecodeOpcode::StoreArrayElement:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.result) &&
               reader.u32(instruction.arrayType);
    case BytecodeOpcode::ConvertArray:
    case BytecodeOpcode::ArrayLength:
    case BytecodeOpcode::ArrayCapacity:
        return resultFirst() && reader.u32(instruction.arrayType);
    case BytecodeOpcode::ArrayPush:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.arrayType);
    case BytecodeOpcode::ArrayPop:
        return resultFirst() && reader.u32(instruction.arrayType);
    case BytecodeOpcode::ArrayRemove:
        return resultFirstSecond() && reader.u32(instruction.arrayType);
    case BytecodeOpcode::ArrayResize:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.third) &&
               reader.u32(instruction.arrayType);
    case BytecodeOpcode::ArrayReserve:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.arrayType);
    case BytecodeOpcode::ArrayClear:
        return reader.u32(instruction.first) && reader.u32(instruction.arrayType);
    case BytecodeOpcode::MakeContainer:
        return reader.u32(instruction.result) && reader.u32(instruction.containerType) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::ContainerCall:
        return resultFirst() && reader.u32(instruction.containerType) && operation() &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::ReferenceContainerElement:
        return resultFirstSecond() && reader.u32(instruction.third) && reader.u32(instruction.containerType) &&
               reader.u32(instruction.referenceType) && selector(4);
    case BytecodeOpcode::ContainerCursorBegin:
        return resultFirst() && reader.u32(instruction.containerType) && selector(2);
    case BytecodeOpcode::ContainerCursorRead:
        return resultFirst() && reader.u32(instruction.containerType) && selector(1);
    case BytecodeOpcode::ContainerCursorNext:
        return resultFirst() && reader.u32(instruction.containerType);
    case BytecodeOpcode::ContainerCursorReference:
        return resultFirst() && reader.u32(instruction.containerType) && reader.u32(instruction.referenceType) &&
               selector(0);
    case BytecodeOpcode::ContainerCursorEnd:
        return reader.u32(instruction.first) && reader.u32(instruction.containerType);
    case BytecodeOpcode::EndValueLifetime:
        return reader.u32(instruction.first);
    case BytecodeOpcode::MakeMap:
        return reader.u32(instruction.result) && reader.u32(instruction.containerType) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::LoadMapValue:
    case BytecodeOpcode::MapContains:
    case BytecodeOpcode::LoadMapKeyAt:
    case BytecodeOpcode::LoadMapValueAt:
        return resultFirstSecond() && reader.u32(instruction.containerType);
    case BytecodeOpcode::StoreMapValue:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.result) &&
               reader.u32(instruction.containerType);
    case BytecodeOpcode::MapLength:
        return resultFirst() && reader.u32(instruction.containerType);
    case BytecodeOpcode::MapTryGet:
        return resultFirstSecond() && reader.u32(instruction.third) && reader.u32(instruction.containerType);
    case BytecodeOpcode::MapRemove:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.containerType);
    case BytecodeOpcode::MapClear:
        return reader.u32(instruction.first) && reader.u32(instruction.containerType);
    case BytecodeOpcode::MakeReference:
        return resultFirst() && reader.u32(instruction.global) && reader.u32(instruction.referenceType);
    case BytecodeOpcode::LoadReferenceFieldPath:
        return resultFirst() && reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::LoadReference:
        return resultFirst() && reader.u32(instruction.referenceType);
    case BytecodeOpcode::StoreReference:
        return reader.u32(instruction.first) && reader.u32(instruction.second) && reader.u32(instruction.referenceType);
    case BytecodeOpcode::ReferenceStructField:
        return resultFirst() && reader.u32(instruction.structType) && reader.u32(instruction.fieldIndex) &&
               reader.u32(instruction.referenceType);
    case BytecodeOpcode::ReferenceArrayElement:
        return resultFirstSecond() && reader.u32(instruction.arrayType) && reader.u32(instruction.referenceType);
    case BytecodeOpcode::FloatTryFromIntegerExact:
        return resultFirstSecond() && reader.u32(instruction.referenceType);
    case BytecodeOpcode::Jump:
    {
        std::uint32_t target = 0;
        if (!reader.u32(target))
        {
            return false;
        }
        instruction.target = target == std::numeric_limits<std::uint32_t>::max() ? kInvalidBytecodeOffset
                                                                                 : static_cast<BytecodeOffset>(target);
        return true;
    }
    case BytecodeOpcode::JumpIfFalse:
    {
        std::uint32_t target = 0;
        if (!reader.u32(instruction.first) || !reader.u32(target))
        {
            return false;
        }
        instruction.target = target == std::numeric_limits<std::uint32_t>::max() ? kInvalidBytecodeOffset
                                                                                 : static_cast<BytecodeOffset>(target);
        return true;
    }
    case BytecodeOpcode::StringReplace:
    case BytecodeOpcode::StringReplaceFirst:
    case BytecodeOpcode::StringCodepointNext:
    case BytecodeOpcode::StringGraphemeNext:
    case BytecodeOpcode::StringViewSubstring:
    case BytecodeOpcode::StringViewFind:
    case BytecodeOpcode::StringViewFindLast:
        return reader.u32(instruction.result) && reader.u32(instruction.first) && reader.u32(instruction.second) &&
               reader.u32(instruction.third);
    case BytecodeOpcode::NativeCall:
    case BytecodeOpcode::HostCall:
    case BytecodeOpcode::Call:
        return reader.u32(instruction.result) && reader.u32(instruction.callee) &&
               reader.u32(instruction.argumentOffset) && reader.u32(instruction.argumentCount);
    case BytecodeOpcode::Assert:
    case BytecodeOpcode::Return:
        return reader.u32(instruction.first);
    }
    return reader.fail("instruction has no COD1 payload decoder", BytecodeFileErrorKind::ArtifactUnsupported);
}

void writeRange(Writer& writer, SourceRange range)
{
    writer.u32(range.sourceId);
    writer.u64(static_cast<std::uint64_t>(range.beginOffset));
    writer.u64(static_cast<std::uint64_t>(range.endOffset));
}

[[nodiscard]] bool readRange(Reader& reader, SourceRange& range)
{
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    if (!reader.u32(range.sourceId) || !reader.u64(begin) || !reader.u64(end))
    {
        return false;
    }
    if (begin > std::numeric_limits<std::size_t>::max() || end > std::numeric_limits<std::size_t>::max() || begin > end)
    {
        return reader.fail("source range is invalid on this host");
    }
    range.beginOffset = static_cast<std::size_t>(begin);
    range.endOffset = static_cast<std::size_t>(end);
    return true;
}

[[nodiscard]] std::expected<std::uint64_t, BytecodeFileError> fieldPathsEncodedSize(const BytecodeProgram& program,
                                                                                    const BytecodeFileLimits& limits)
{
    if (program.fieldPathSteps.empty())
    {
        return 0;
    }
    if (!fitsU32(program.fieldPathSteps.size()) || program.fieldPathSteps.size() > limits.maximumEntriesPerTable ||
        program.fieldPathSteps.size() > limits.maximumDecodedFieldPathBytes / sizeof(IrFieldPathStep))
    {
        return std::unexpected(makeError(
            0, "field path count exceeds the configured limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    for (const auto& step : program.fieldPathSteps)
    {
        if (step.beginOffset > step.endOffset ||
            (step.sourceId == kInvalidSourceId && (step.beginOffset != 0 || step.endOffset != 0)))
        {
            return std::unexpected(makeError(0, "field path source range is not canonical"));
        }
    }
    return kFieldPathHeaderSize + static_cast<std::uint64_t>(program.fieldPathSteps.size()) * kFieldPathRecordSize;
}

[[nodiscard]] bool parseFieldPathsSection(const SectionView& view,
                                          const BytecodeFileLimits& limits,
                                          BytecodeProgram& program,
                                          BytecodeFileError& error)
{
    Reader reader(view.bytes, view.offset);
    std::uint32_t tag = 0;
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint32_t count = 0;
    std::uint32_t recordSize = 0;
    if ((view.flags & kRequiredSection) == 0)
    {
        error = makeError(view.offset, "field paths must be a required section");
        return false;
    }
    if (!reader.u32(tag) || !reader.u16(major) || !reader.u16(minor) || !reader.u32(count) || !reader.u32(recordSize))
    {
        error = reader.error();
        return false;
    }
    if (tag != kFieldPathEncodingTag || major != 1 || minor != 0 || recordSize != kFieldPathRecordSize)
    {
        error = makeError(view.offset, "unsupported field path encoding", BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (count > limits.maximumEntriesPerTable || count > limits.maximumDecodedFieldPathBytes / sizeof(IrFieldPathStep))
    {
        error = makeError(
            view.offset, "field path count exceeds the configured limit", BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }
    if (count == 0 || static_cast<std::uint64_t>(count) * kFieldPathRecordSize != reader.remaining())
    {
        error = makeError(view.offset, "field path records do not match the section bounds");
        return false;
    }
    program.fieldPathSteps.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::uint32_t fieldIndex = 0;
        SourceRange range;
        if (!reader.u32(fieldIndex) || !readRange(reader, range))
        {
            error = reader.error();
            return false;
        }
        if (range.sourceId == kInvalidSourceId && (range.beginOffset != 0 || range.endOffset != 0))
        {
            error = makeError(view.offset + reader.position(), "field path source range is not canonical");
            return false;
        }
        program.fieldPathSteps.emplace_back(fieldIndex, range);
    }
    return true;
}

[[nodiscard]] bool sourceRangesEqual(const SourceRange& left, const SourceRange& right) noexcept
{
    return left.sourceId == right.sourceId && left.beginOffset == right.beginOffset &&
           left.endOffset == right.endOffset;
}

[[nodiscard]] std::uint8_t uleb32Size(std::uint32_t value) noexcept
{
    std::uint8_t size = 1;
    while (value >= 0x80U)
    {
        value >>= 7U;
        ++size;
    }
    return size;
}

void writeUleb32(Writer& writer, std::uint32_t value)
{
    do
    {
        std::uint8_t byte = static_cast<std::uint8_t>(value & 0x7fU);
        value >>= 7U;
        if (value != 0)
        {
            byte |= 0x80U;
        }
        writer.u8(byte);
    } while (value != 0);
}

[[nodiscard]] bool readCanonicalUleb32(Reader& reader, std::uint32_t& value, std::string_view field)
{
    std::uint32_t decoded = 0;
    for (std::uint32_t index = 0; index < 5; ++index)
    {
        std::uint8_t byte = 0;
        if (!reader.u8(byte))
        {
            return false;
        }
        const std::uint8_t payload = byte & 0x7fU;
        if (index == 4 && ((byte & 0x80U) != 0 || payload > 0x0fU))
        {
            return reader.fail(std::string(field) + " exceeds canonical u32 LEB128");
        }
        decoded |= static_cast<std::uint32_t>(payload) << (index * 7U);
        if ((byte & 0x80U) == 0)
        {
            if (index != 0 && payload == 0)
            {
                return reader.fail(std::string(field) + " is not minimally encoded");
            }
            value = decoded;
            return true;
        }
    }
    return reader.fail(std::string(field) + " exceeds canonical u32 LEB128");
}

struct DebugFunctionMapping
{
    std::uint32_t functionId = 0;
    SourceRange range;
};

struct DebugInstructionRun
{
    std::uint32_t startDelta = 0;
    std::uint32_t length = 0;
    SourceRange range;
};

struct DebugMapData
{
    std::vector<DebugFunctionMapping> functions;
    std::vector<DebugInstructionRun> instructionRuns;
};

[[nodiscard]] std::expected<std::optional<DebugMapData>, BytecodeFileError>
buildDebugMapData(const BytecodeProgram& program, const BytecodeFileLimits& limits)
{
    if (!fitsU32(program.functions.size()) || program.functions.size() > limits.maximumEntriesPerTable)
    {
        return std::unexpected(makeError(
            0, "source-map function table exceeds the configured limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }

    std::uint64_t functionMappingCount = 0;
    std::uint64_t instructionCount = 0;
    std::uint64_t instructionRunCount = 0;
    bool activeRun = false;
    SourceRange activeRange;

    const auto addMapping = [&](std::uint64_t& count, std::string_view what) -> std::expected<void, BytecodeFileError>
    {
        std::uint64_t next = 0;
        if (!checkedAdd(count, 1, next) || next > limits.maximumEntriesPerTable ||
            next > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(makeError(
                0, std::string(what) + " exceeds the configured limit", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        count = next;
        return {};
    };

    for (const BytecodeFunction& function : program.functions)
    {
        if (function.range.isValid())
        {
            if (auto added = addMapping(functionMappingCount, "source-map function mapping count"); !added)
            {
                return std::unexpected(added.error());
            }
        }
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            std::uint64_t nextInstructionCount = 0;
            if (!checkedAdd(instructionCount, 1, nextInstructionCount) ||
                nextInstructionCount > limits.maximumEntriesPerTable ||
                nextInstructionCount > std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(makeError(0,
                                                 "source-map instruction count exceeds the configured limit",
                                                 BytecodeFileErrorKind::ResourceLimitExceeded));
            }
            instructionCount = nextInstructionCount;

            if (instruction.range.isValid())
            {
                if (!activeRun)
                {
                    activeRun = true;
                    activeRange = instruction.range;
                }
                else if (!sourceRangesEqual(activeRange, instruction.range))
                {
                    if (auto added = addMapping(instructionRunCount, "source-map instruction run count"); !added)
                    {
                        return std::unexpected(added.error());
                    }
                    activeRange = instruction.range;
                }
            }
            else if (activeRun)
            {
                if (auto added = addMapping(instructionRunCount, "source-map instruction run count"); !added)
                {
                    return std::unexpected(added.error());
                }
                activeRun = false;
            }
        }
    }
    if (activeRun)
    {
        if (auto added = addMapping(instructionRunCount, "source-map instruction run count"); !added)
        {
            return std::unexpected(added.error());
        }
    }

    if (functionMappingCount == 0 && instructionRunCount == 0)
    {
        return std::optional<DebugMapData>{};
    }

    DebugMapData data;
    data.functions.reserve(static_cast<std::size_t>(functionMappingCount));
    data.instructionRuns.reserve(static_cast<std::size_t>(instructionRunCount));
    for (std::size_t functionId = 0; functionId < program.functions.size(); ++functionId)
    {
        const SourceRange range = program.functions[functionId].range;
        if (!range.isValid())
        {
            continue;
        }
        data.functions.push_back(DebugFunctionMapping{
            .functionId = static_cast<std::uint32_t>(functionId),
            .range = range,
        });
    }

    std::uint64_t flatOrdinal = 0;
    std::uint64_t previousEnd = 0;
    activeRun = false;
    std::uint64_t activeStart = 0;
    std::uint64_t activeLength = 0;
    const auto flushRun = [&]() -> std::expected<void, BytecodeFileError>
    {
        if (!activeRun)
        {
            return {};
        }
        if (activeStart < previousEnd || activeStart - previousEnd > std::numeric_limits<std::uint32_t>::max() ||
            activeLength == 0 || activeLength > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(makeError(0,
                                             "source-map instruction run exceeds the v1 u32 limit",
                                             BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        if (data.instructionRuns.size() >= instructionRunCount)
        {
            return std::unexpected(makeError(
                0, "source-map instruction run count changed during encoding", BytecodeFileErrorKind::InternalFailure));
        }
        data.instructionRuns.push_back(DebugInstructionRun{
            .startDelta = static_cast<std::uint32_t>(activeStart - previousEnd),
            .length = static_cast<std::uint32_t>(activeLength),
            .range = activeRange,
        });
        if (!checkedAdd(activeStart, activeLength, previousEnd))
        {
            return std::unexpected(makeError(0, "source-map instruction run end overflows u64"));
        }
        activeRun = false;
        return {};
    };

    for (const BytecodeFunction& function : program.functions)
    {
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            if (instruction.range.isValid())
            {
                if (activeRun && sourceRangesEqual(activeRange, instruction.range))
                {
                    if (!checkedAdd(activeLength, 1, activeLength) ||
                        activeLength > std::numeric_limits<std::uint32_t>::max())
                    {
                        return std::unexpected(makeError(0,
                                                         "source-map instruction run exceeds the v1 u32 limit",
                                                         BytecodeFileErrorKind::ResourceLimitExceeded));
                    }
                }
                else
                {
                    if (auto flushed = flushRun(); !flushed)
                    {
                        return std::unexpected(flushed.error());
                    }
                    activeRun = true;
                    activeRange = instruction.range;
                    activeStart = flatOrdinal;
                    activeLength = 1;
                }
            }
            else
            {
                if (auto flushed = flushRun(); !flushed)
                {
                    return std::unexpected(flushed.error());
                }
            }
            if (flatOrdinal == std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(makeError(0,
                                                 "source-map flat instruction count exceeds the v1 u32 limit",
                                                 BytecodeFileErrorKind::ResourceLimitExceeded));
            }
            ++flatOrdinal;
        }
    }
    if (auto flushed = flushRun(); !flushed)
    {
        return std::unexpected(flushed.error());
    }

    if (data.functions.size() != functionMappingCount || data.instructionRuns.size() != instructionRunCount)
    {
        return std::unexpected(
            makeError(0, "source-map mapping count changed during encoding", BytecodeFileErrorKind::InternalFailure));
    }
    return std::optional<DebugMapData>{std::move(data)};
}

[[nodiscard]] std::expected<std::uint64_t, BytecodeFileError> debugMapEncodedSize(const DebugMapData& data)
{
    std::uint64_t size = kSourceMapHeaderSize;
    std::uint32_t previousFunction = 0;
    bool firstFunction = true;
    for (const DebugFunctionMapping& mapping : data.functions)
    {
        const std::uint32_t delta = firstFunction ? mapping.functionId : mapping.functionId - previousFunction;
        firstFunction = false;
        previousFunction = mapping.functionId;
        if (!checkedAdd(size, uleb32Size(delta), size) || !checkedAdd(size, 20, size))
        {
            return std::unexpected(makeError(0, "source-map section size overflows u64"));
        }
    }
    for (const DebugInstructionRun& run : data.instructionRuns)
    {
        if (!checkedAdd(size, uleb32Size(run.startDelta), size) || !checkedAdd(size, uleb32Size(run.length), size) ||
            !checkedAdd(size, 20, size))
        {
            return std::unexpected(makeError(0, "source-map section size overflows u64"));
        }
    }
    return size;
}

[[nodiscard]] std::expected<Writer, BytecodeFileError> buildDebugSection(const DebugMapData& data)
{
    auto encodedSize = debugMapEncodedSize(data);
    if (!encodedSize)
    {
        return std::unexpected(encodedSize.error());
    }
    if (*encodedSize > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(makeError(
            0, "source-map section exceeds the host container limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }

    Writer writer;
    writer.bytes.reserve(static_cast<std::size_t>(*encodedSize));
    writer.u32(kSourceMapEncodingTag);
    writer.u32(kSourceMapHeaderSize);
    writer.u32(0);
    writer.u32(static_cast<std::uint32_t>(data.functions.size()));
    writer.u32(static_cast<std::uint32_t>(data.instructionRuns.size()));
    writer.u32(0);

    std::uint32_t previousFunction = 0;
    bool firstFunction = true;
    for (const DebugFunctionMapping& mapping : data.functions)
    {
        const std::uint32_t delta = firstFunction ? mapping.functionId : mapping.functionId - previousFunction;
        firstFunction = false;
        previousFunction = mapping.functionId;
        writeUleb32(writer, delta);
        writeRange(writer, mapping.range);
    }
    for (const DebugInstructionRun& run : data.instructionRuns)
    {
        writeUleb32(writer, run.startDelta);
        writeUleb32(writer, run.length);
        writeRange(writer, run.range);
    }
    if (writer.bytes.size() != *encodedSize)
    {
        return std::unexpected(makeError(
            0, "source-map serializer disagrees with its size preflight", BytecodeFileErrorKind::InternalFailure));
    }
    return writer;
}

void writeTypeMetadata(Writer& writer, const IrTypeMetadata& metadata)
{
    writer.u32(encodeValueType(metadata.type));
    writer.u32(metadata.enumType);
    writer.u32(metadata.structType);
    writer.u32(metadata.arrayType);
    writer.u32(metadata.containerType);
    writer.u32(metadata.referenceType);
}

[[nodiscard]] bool readTypeMetadata(Reader& reader, IrTypeMetadata& metadata)
{
    std::uint32_t type = 0;
    if (!reader.u32(type) || !reader.u32(metadata.enumType) || !reader.u32(metadata.structType) ||
        !reader.u32(metadata.arrayType) || !reader.u32(metadata.containerType) || !reader.u32(metadata.referenceType))
    {
        return false;
    }
    if (!decodeValueType(type, metadata.type))
    {
        return reader.fail("type metadata contains an unknown value type", BytecodeFileErrorKind::ArtifactUnsupported);
    }
    return true;
}

void writeStoredType(Writer& writer,
                     ValueType type,
                     IrEnumId enumType,
                     IrStructId structType,
                     IrArrayId arrayType,
                     IrContainerId containerType,
                     IrReferenceId referenceType)
{
    writeTypeMetadata(writer,
                      IrTypeMetadata{
                          .type = type,
                          .enumType = enumType,
                          .structType = structType,
                          .arrayType = arrayType,
                          .containerType = containerType,
                          .referenceType = referenceType,
                      });
}

[[nodiscard]] bool readStoredType(Reader& reader,
                                  ValueType& type,
                                  IrEnumId& enumType,
                                  IrStructId& structType,
                                  IrArrayId& arrayType,
                                  IrContainerId& containerType,
                                  IrReferenceId& referenceType)
{
    IrTypeMetadata metadata;
    if (!readTypeMetadata(reader, metadata))
    {
        return false;
    }
    type = metadata.type;
    enumType = metadata.enumType;
    structType = metadata.structType;
    arrayType = metadata.arrayType;
    containerType = metadata.containerType;
    referenceType = metadata.referenceType;
    return true;
}

[[nodiscard]] bool countAllowed(Reader& reader,
                                std::uint32_t count,
                                const BytecodeFileLimits& limits,
                                std::size_t minimumEntryBytes,
                                std::string_view table)
{
    if (count > limits.maximumEntriesPerTable)
    {
        return reader.fail(std::string(table) + " count exceeds the configured limit",
                           BytecodeFileErrorKind::ResourceLimitExceeded);
    }
    if (minimumEntryBytes != 0 && static_cast<std::uint64_t>(count) > reader.remaining() / minimumEntryBytes)
    {
        return reader.fail(std::string(table) + " count exceeds the section bounds");
    }
    return true;
}

[[nodiscard]] bool validUtf8(std::span<const std::byte> bytes) noexcept
{
    if (bytes.empty())
    {
        return true;
    }
    return unicode::isValidUtf8(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}

[[nodiscard]] bool validUtf8(std::string_view text) noexcept
{
    return validUtf8(std::as_bytes(std::span(text.data(), text.size())));
}

[[nodiscard]] bool validLinkSymbolKind(BytecodeLinkSymbolKind kind) noexcept
{
    switch (kind)
    {
    case BytecodeLinkSymbolKind::Function:
    case BytecodeLinkSymbolKind::Global:
    case BytecodeLinkSymbolKind::Enum:
    case BytecodeLinkSymbolKind::Struct:
    case BytecodeLinkSymbolKind::UnitDependency:
        return true;
    }
    return false;
}

[[nodiscard]] bool invalidLinkType(const IrTypeMetadata& type) noexcept
{
    return type.type == ValueType::Invalid && type.enumType == kInvalidIrEnumId &&
           type.structType == kInvalidIrStructId && type.arrayType == kInvalidIrArrayId &&
           type.containerType == kInvalidIrContainerId && type.referenceType == kInvalidIrReferenceId;
}

[[nodiscard]] bool noLinkStructuralIds(const IrTypeMetadata& type) noexcept
{
    return type.structType == kInvalidIrStructId && type.arrayType == kInvalidIrArrayId &&
           type.containerType == kInvalidIrContainerId && type.referenceType == kInvalidIrReferenceId;
}

// LinkType has an explicit, platform-independent tagged shape. Validate that
// shape before any linker interprets an ID as a table index. Actual local
// bounds and imported nominal kinds are checked by the link verifier because
// they require the surrounding artifact.
[[nodiscard]] bool validLinkTypeShape(const IrTypeMetadata& type, bool allowInvalid, bool allowVoid) noexcept
{
    if (type.type == ValueType::Invalid)
    {
        return allowInvalid && type.enumType == kInvalidIrEnumId && noLinkStructuralIds(type);
    }
    if (type.type == ValueType::Void)
    {
        return allowVoid && type.enumType == kInvalidIrEnumId && noLinkStructuralIds(type);
    }
    if (type.enumType != kInvalidIrEnumId && !isIntegerType(type.type))
    {
        return false;
    }

    switch (type.type)
    {
    case ValueType::Struct:
        return type.enumType == kInvalidIrEnumId && type.structType != kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::FixedArray:
    case ValueType::DynamicArray:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType <= kBytecodeLocalIdMaximum && type.containerType == kInvalidIrContainerId &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::Container:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType <= kBytecodeLocalIdMaximum &&
               type.referenceType == kInvalidIrReferenceId;
    case ValueType::Reference:
        return type.enumType == kInvalidIrEnumId && type.structType == kInvalidIrStructId &&
               type.arrayType == kInvalidIrArrayId && type.containerType == kInvalidIrContainerId &&
               type.referenceType <= kBytecodeLocalIdMaximum;
    default:
        return noLinkStructuralIds(type);
    }
}

[[nodiscard]] std::expected<std::uint64_t, BytecodeFileError> validateLinkInterfacePayload(
    const BytecodeLinkSymbol& symbol, const BytecodeFileLimits& limits, std::uint64_t baseOffset = 0)
{
    if (symbol.kind == BytecodeLinkSymbolKind::UnitDependency)
    {
        if (!symbol.interfaceBytes.empty())
        {
            return std::unexpected(makeError(baseOffset, "unit dependency interface must be empty"));
        }
        return 0;
    }

    Reader reader(symbol.interfaceBytes, baseOffset);
    std::uint64_t textBytes = 0;
    const auto readName = [&](std::string_view context) -> bool
    {
        std::uint32_t size = 0;
        std::span<const std::byte> bytes;
        if (!reader.u32(size) || size > reader.remaining() || !reader.raw(size, bytes))
        {
            return false;
        }
        if (!validUtf8(bytes))
        {
            return reader.fail(std::string(context) + " is not canonical UTF-8");
        }
        if (!checkedAdd(textBytes, size, textBytes))
        {
            return reader.fail(std::string(context) + " exceeds the configured text-byte limit");
        }
        if (textBytes > limits.maximumStringBytes)
        {
            return reader.fail(std::string(context) + " exceeds the configured text-byte limit",
                               BytecodeFileErrorKind::ResourceLimitExceeded);
        }
        return true;
    };

    switch (symbol.kind)
    {
    case BytecodeLinkSymbolKind::Function:
    {
        IrTypeMetadata returnType;
        IrTypeMetadata ownerType;
        std::uint32_t parameterCount = 0;
        if (!readTypeMetadata(reader, returnType) || !readTypeMetadata(reader, ownerType) ||
            !reader.u32(parameterCount) || !countAllowed(reader, parameterCount, limits, 28, "link parameter"))
        {
            break;
        }
        if (!validLinkTypeShape(returnType, false, true))
        {
            static_cast<void>(reader.fail("function return LinkType shape is invalid"));
            break;
        }
        if ((!symbol.method && !invalidLinkType(ownerType)) ||
            (symbol.method && (!validLinkTypeShape(ownerType, false, false) || ownerType.type != ValueType::Struct)))
        {
            static_cast<void>(reader.fail("function owner type does not match its method flag"));
            break;
        }
        for (std::uint32_t index = 0; index < parameterCount; ++index)
        {
            IrTypeMetadata parameterType;
            if (!readName("link parameter name") || !readTypeMetadata(reader, parameterType))
            {
                break;
            }
            if (!validLinkTypeShape(parameterType, false, false))
            {
                static_cast<void>(reader.fail("function parameter LinkType shape is invalid"));
                break;
            }
        }
        break;
    }
    case BytecodeLinkSymbolKind::Global:
    {
        IrTypeMetadata valueType;
        if (readTypeMetadata(reader, valueType) && !validLinkTypeShape(valueType, false, false))
        {
            static_cast<void>(reader.fail("global LinkType shape is invalid"));
        }
        break;
    }
    case BytecodeLinkSymbolKind::Enum:
    {
        std::uint32_t underlyingValueType = 0;
        std::uint32_t isFlags = 0;
        std::uint32_t memberCount = 0;
        std::uint32_t reserved = 0;
        ValueType decodedUnderlyingType = ValueType::Invalid;
        if (!reader.u32(underlyingValueType) || !reader.u32(isFlags) || !reader.u32(memberCount) ||
            !reader.u32(reserved) || !decodeValueType(underlyingValueType, decodedUnderlyingType) ||
            !isIntegerType(decodedUnderlyingType) || isFlags > 1 || reserved != 0 ||
            !countAllowed(reader, memberCount, limits, 12, "link enum member"))
        {
            if (reader.error().message.empty())
            {
                static_cast<void>(reader.fail("link enum interface header is invalid"));
            }
            break;
        }
        for (std::uint32_t index = 0; index < memberCount; ++index)
        {
            std::uint64_t value = 0;
            if (!readName("link enum member name") || !reader.u64(value))
            {
                break;
            }
        }
        break;
    }
    case BytecodeLinkSymbolKind::Struct:
    {
        std::uint32_t fieldCount = 0;
        std::uint32_t hostObject = 0;
        if (!reader.u32(fieldCount) || !reader.u32(hostObject) ||
            !countAllowed(reader, fieldCount, limits, 28, "link struct field"))
        {
            break;
        }
        if (!interop::validHostObjectTypeBits(hostObject) || (hostObject != 0 && fieldCount != 0))
        {
            static_cast<void>(reader.fail("invalid opaque host object link contract"));
            break;
        }
        for (std::uint32_t index = 0; index < fieldCount; ++index)
        {
            IrTypeMetadata fieldType;
            if (!readName("link struct field name") || !readTypeMetadata(reader, fieldType))
            {
                break;
            }
            if (!validLinkTypeShape(fieldType, false, false))
            {
                static_cast<void>(reader.fail("struct field LinkType shape is invalid"));
                break;
            }
        }
        break;
    }
    case BytecodeLinkSymbolKind::UnitDependency:
        break;
    }

    if (!reader.error().message.empty())
    {
        return std::unexpected(reader.error());
    }
    if (!reader.finish("link symbol interface"))
    {
        return std::unexpected(reader.error());
    }
    return textBytes;
}

[[nodiscard]] bool linkSymbolLess(const BytecodeLinkSymbol& left, const BytecodeLinkSymbol& right) noexcept
{
    if (left.provider != right.provider)
    {
        return left.provider < right.provider;
    }
    if (left.module != right.module)
    {
        return left.module < right.module;
    }
    if (left.kind != right.kind)
    {
        return static_cast<std::uint32_t>(left.kind) < static_cast<std::uint32_t>(right.kind);
    }
    if (left.name != right.name)
    {
        return left.name < right.name;
    }
    return std::lexicographical_compare(left.interfaceBytes.begin(),
                                        left.interfaceBytes.end(),
                                        right.interfaceBytes.begin(),
                                        right.interfaceBytes.end());
}

[[nodiscard]] std::expected<std::uint64_t, BytecodeFileError>
validateLinkSectionEncoding(const BytecodeLinkSection& section, bool imports, const BytecodeFileLimits& limits)
{
    constexpr std::uint64_t kHeaderBytes = 24;
    constexpr std::uint64_t kRecordBaseBytes = 32;
    if (section.unitName.empty() || !validUtf8(section.unitName) || !fitsU32(section.unitName.size()))
    {
        return std::unexpected(makeError(0, "link unit name must be non-empty canonical UTF-8 within u32 size"));
    }
    if (section.symbols.size() > limits.maximumEntriesPerTable || !fitsU32(section.symbols.size()))
    {
        return std::unexpected(makeError(
            0, "link symbol count exceeds the configured entry limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }

    std::uint64_t sectionSize = kHeaderBytes;
    std::uint64_t textBytes = section.unitName.size();
    if (textBytes > limits.maximumStringBytes)
    {
        return std::unexpected(makeError(
            0, "link symbol text exceeds the configured byte limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    if (!checkedAdd(sectionSize, section.unitName.size(), sectionSize))
    {
        return std::unexpected(makeError(0, "link section size overflows u64"));
    }

    for (std::size_t index = 0; index < section.symbols.size(); ++index)
    {
        const BytecodeLinkSymbol& symbol = section.symbols[index];
        if (!validLinkSymbolKind(symbol.kind))
        {
            return std::unexpected(
                makeError(0, "link symbol kind is invalid", BytecodeFileErrorKind::ArtifactUnsupported));
        }
        if (symbol.executionKind > FunctionKind::Generator ||
            (symbol.kind != BytecodeLinkSymbolKind::Function && symbol.executionKind != FunctionKind::Ordinary))
        {
            return std::unexpected(makeError(0, "link symbol execution kind is invalid"));
        }
        auto interfaceText = validateLinkInterfacePayload(symbol, limits);
        if (!interfaceText)
        {
            return std::unexpected(interfaceText.error());
        }
        if (!validUtf8(symbol.provider) || !validUtf8(symbol.module) || !validUtf8(symbol.name) ||
            !fitsU32(symbol.provider.size()) || !fitsU32(symbol.module.size()) || !fitsU32(symbol.name.size()) ||
            !fitsU32(symbol.interfaceBytes.size()))
        {
            return std::unexpected(makeError(0, "link symbol text/interface exceeds its canonical encoding"));
        }

        const bool unitDependency = symbol.kind == BytecodeLinkSymbolKind::UnitDependency;
        if (unitDependency)
        {
            if (!imports || symbol.method || symbol.targetId != 0xffffffffU || symbol.provider.empty() ||
                !symbol.module.empty() || !symbol.name.empty())
            {
                return std::unexpected(makeError(0, "unit dependency record fields are invalid"));
            }
        }
        else
        {
            if (symbol.provider.empty() || symbol.module.empty() || symbol.name.empty() ||
                (symbol.method && symbol.kind != BytecodeLinkSymbolKind::Function))
            {
                return std::unexpected(makeError(0, "link symbol identity or method flag is invalid"));
            }
            if (imports)
            {
                if (index > kBytecodeLocalIdMaximum ||
                    symbol.targetId != (kBytecodeImportedIdMask | static_cast<std::uint32_t>(index)))
                {
                    return std::unexpected(makeError(0, "import target id does not encode its canonical record index"));
                }
            }
            else if (symbol.targetId > kBytecodeLocalIdMaximum || symbol.provider != section.unitName)
            {
                return std::unexpected(makeError(0, "export target/provider is not local to the link unit"));
            }
        }

        if (index != 0 && !linkSymbolLess(section.symbols[index - 1], symbol))
        {
            return std::unexpected(makeError(0, "link symbol records are duplicate or not canonically ordered"));
        }

        std::uint64_t recordSize = kRecordBaseBytes;
        for (const std::size_t size :
             {symbol.provider.size(), symbol.module.size(), symbol.name.size(), symbol.interfaceBytes.size()})
        {
            if (!checkedAdd(recordSize, size, recordSize))
            {
                return std::unexpected(makeError(0, "link symbol record size overflows u64"));
            }
        }
        if (recordSize > std::numeric_limits<std::uint32_t>::max() || !checkedAdd(sectionSize, recordSize, sectionSize))
        {
            return std::unexpected(makeError(0, "link section size exceeds the u32/u64 limit"));
        }
        for (const std::size_t size : {symbol.provider.size(), symbol.module.size(), symbol.name.size()})
        {
            if (!checkedAdd(textBytes, size, textBytes))
            {
                return std::unexpected(makeError(0, "link symbol text exceeds the configured byte limit"));
            }
            if (textBytes > limits.maximumStringBytes)
            {
                return std::unexpected(makeError(0,
                                                 "link symbol text exceeds the configured byte limit",
                                                 BytecodeFileErrorKind::ResourceLimitExceeded));
            }
        }
        if (!checkedAdd(textBytes, *interfaceText, textBytes))
        {
            return std::unexpected(makeError(0, "link interface text exceeds the configured byte limit"));
        }
        if (textBytes > limits.maximumStringBytes)
        {
            return std::unexpected(makeError(0,
                                             "link interface text exceeds the configured byte limit",
                                             BytecodeFileErrorKind::ResourceLimitExceeded));
        }
    }
    return sectionSize;
}

[[nodiscard]] std::expected<std::array<std::uint64_t, 2>, BytecodeFileError>
validateLinkMetadataEncoding(const BytecodeLinkMetadata& metadata, const BytecodeFileLimits& limits)
{
    if (metadata.imports.unitName != metadata.exports.unitName)
    {
        return std::unexpected(makeError(0, "Imports and Exports sections use different link unit names"));
    }
    auto imports = validateLinkSectionEncoding(metadata.imports, true, limits);
    if (!imports)
    {
        return std::unexpected(imports.error());
    }
    auto exports = validateLinkSectionEncoding(metadata.exports, false, limits);
    if (!exports)
    {
        return std::unexpected(exports.error());
    }
    return std::array<std::uint64_t, 2>{*imports, *exports};
}

detail::ConcurrencyEncodingLimits concurrencyEncodingLimits(const BytecodeFileLimits& limits)
{
    return {.maximumBytes = limits.maximumFileBytes,
            .maximumDecodedBytes = limits.maximumDecodedConcurrencyBytes,
            .maximumEntries = limits.maximumEntriesPerTable,
            .resource = limits.memoryResource};
}

BytecodeFileError concurrencyEncodingError(detail::ConcurrencyEncodingError error, std::uint64_t offset = 0)
{
    auto kind = BytecodeFileErrorKind::ArtifactStructureInvalid;
    switch (error)
    {
    case detail::ConcurrencyEncodingError::Malformed:
        break;
    case detail::ConcurrencyEncodingError::Unsupported:
        kind = BytecodeFileErrorKind::ArtifactUnsupported;
        break;
    case detail::ConcurrencyEncodingError::ResourceLimit:
        kind = BytecodeFileErrorKind::ResourceLimitExceeded;
        break;
    case detail::ConcurrencyEncodingError::OutOfMemory:
        kind = BytecodeFileErrorKind::OutOfMemory;
        break;
    case detail::ConcurrencyEncodingError::InternalFailure:
        kind = BytecodeFileErrorKind::InternalFailure;
        break;
    }
    return makeError(offset, "invalid concurrency metadata section", kind);
}

HostImportEncodingLimits hostEncodingLimits(const BytecodeFileLimits& limits)
{
    return {.maximumBytes = runtime::physicalSizeLimit(
                std::min<std::uint64_t>(limits.maximumFileBytes, std::uint64_t{16} * 1024U * 1024U)),
            .maximumBindings = limits.maximumEntriesPerTable,
            .maximumParameters = limits.maximumEntriesPerTable,
            .maximumStringBytes = static_cast<std::size_t>(
                std::min<std::uint64_t>(limits.maximumStringBytes, std::numeric_limits<std::size_t>::max())),
            .resource = limits.memoryResource};
}

BytecodeFileError hostEncodingError(HostImportEncodingError error, std::uint64_t offset = 0)
{
    auto kind = BytecodeFileErrorKind::ArtifactStructureInvalid;
    switch (error)
    {
    case HostImportEncodingError::Unsupported:
        kind = BytecodeFileErrorKind::ArtifactUnsupported;
        break;
    case HostImportEncodingError::ResourceLimit:
        kind = BytecodeFileErrorKind::ResourceLimitExceeded;
        break;
    case HostImportEncodingError::OutOfMemory:
        kind = BytecodeFileErrorKind::OutOfMemory;
        break;
    case HostImportEncodingError::InternalFailure:
        kind = BytecodeFileErrorKind::InternalFailure;
        break;
    case HostImportEncodingError::Malformed:
        break;
    }
    return makeError(offset, "host import section encoding is invalid or exceeds its limits", kind);
}

[[nodiscard]] std::expected<std::uint64_t, BytecodeFileError>
nativeBindingsEncodedSize(const BytecodeProgram& program, const BytecodeFileLimits& limits)
{
    if (program.nativeBindings.empty())
    {
        return 0;
    }
    if (program.nativeBindings.size() > limits.maximumEntriesPerTable ||
        program.nativeBindings.size() > interop::kMaximumNativeDeclarations)
    {
        return std::unexpected(
            makeError(0, "native binding count exceeds limits", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    std::uint64_t size = 8;
    std::uint64_t stringBytes = 0;
    const auto addString = [&](std::string_view value)
    {
        return value.size() <= interop::kMaximumNativeStringBytes && checkedAdd(size, 4 + value.size(), size) &&
               checkedAdd(stringBytes, value.size(), stringBytes);
    };
    for (const auto& binding : program.nativeBindings)
    {
        if (!checkedAdd(size, 4, size) || !addString(binding.target))
        {
            return std::unexpected(
                makeError(0, "native binding size overflows", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        if (interop::nativeReturnedTextType(binding.result) &&
            (!checkedAdd(size, interop::nativeTextCounted(binding.result) ? 10 : 6, size) ||
             !addString(binding.releaseName)))
        {
            return std::unexpected(
                makeError(0, "native return metadata size overflows", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        if (const auto valid = interop::validateNativeBinding(binding); !valid)
        {
            interop::detail::propagateNativeBindingFailure(valid.error().kind);
            return std::unexpected(makeError(0, "invalid native binding metadata"));
        }
        if (!checkedAdd(size, 5, size) || !addString(binding.provider) || !addString(binding.declarationIdentity) ||
            !addString(binding.qualifiedName) || !addString(binding.symbol) || !addString(binding.nativeResult))
        {
            return std::unexpected(
                makeError(0, "native binding size exceeds limits", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        for (const auto& parameter : binding.nativeParameters)
        {
            if (!checkedAdd(size, 1, size) || !addString(parameter))
            {
                return std::unexpected(
                    makeError(0, "native parameter size exceeds limits", BytecodeFileErrorKind::ResourceLimitExceeded));
            }
        }
        if (!checkedAdd(size, 4 + binding.lengths.size() * 5, size))
        {
            return std::unexpected(makeError(0, "native length metadata size overflows"));
        }
        for (const auto& length : binding.lengths)
        {
            if (!addString(length.nativeType))
            {
                return std::unexpected(makeError(0, "native length spelling exceeds limits"));
            }
        }
        if (size > interop::kMaximumNativeDeclarationBytes || stringBytes > limits.maximumStringBytes)
        {
            return std::unexpected(
                makeError(0, "native binding payload exceeds limits", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
    }
    return size;
}

[[nodiscard]] Writer buildNativeBindingsSection(const BytecodeProgram& program)
{
    Writer writer;
    writer.text("NB11");
    writer.u32(static_cast<std::uint32_t>(program.nativeBindings.size()));
    const auto text = [&](std::string_view value)
    {
        writer.u32(static_cast<std::uint32_t>(value.size()));
        writer.text(value);
    };
    for (const auto& binding : program.nativeBindings)
    {
        text(binding.provider);
        text(binding.declarationIdentity);
        text(binding.qualifiedName);
        text(binding.symbol);
        writer.u8(binding.registered ? 1 : 0);
        writer.u8(static_cast<std::uint8_t>(binding.threading));
        writer.u8(static_cast<std::uint8_t>(binding.languageLinkage));
        writer.u8(static_cast<std::uint8_t>(binding.result));
        text(binding.nativeResult);
        writer.u32(static_cast<std::uint32_t>(binding.parameters.size()));
        for (std::size_t i = 0; i < binding.parameters.size(); ++i)
        {
            writer.u8(static_cast<std::uint8_t>(binding.parameters[i]));
            text(binding.nativeParameters[i]);
        }
        writer.u32(static_cast<std::uint32_t>(binding.lengths.size()));
        for (const auto& length : binding.lengths)
        {
            writer.u16(length.position);
            writer.u16(length.source);
            writer.u8(static_cast<std::uint8_t>(length.type));
            text(length.nativeType);
        }
        writer.u8(binding.callingConvention);
        text(binding.target);
        if (interop::nativeReturnedTextType(binding.result))
        {
            writer.u8(static_cast<std::uint8_t>(binding.returnOwnership));
            writer.u32(binding.maximumReturnCodeUnits);
            text(binding.releaseName);
            writer.u8(static_cast<std::uint8_t>(binding.releaseLanguageLinkage));
            if (interop::nativeTextCounted(binding.result))
            {
                writer.u32(binding.returnLengthParameter);
            }
        }
    }
    return writer;
}

[[nodiscard]] bool parseNativeBindingsSection(const SectionView& section,
                                              const BytecodeFileLimits& limits,
                                              BytecodeProgram& program,
                                              BytecodeFileError& error)
{
    Reader reader(section.bytes, section.offset);
    if ((section.flags & kRequiredSection) == 0 || section.bytes.size() > interop::kMaximumNativeDeclarationBytes)
    {
        error = makeError(section.offset, "native bindings require a bounded required section");
        return false;
    }
    std::span<const std::byte> tag;
    std::uint32_t count = 0;
    if (!reader.raw(4, tag) || !reader.u32(count))
    {
        error = reader.error();
        return false;
    }
    const auto encoding = std::string_view(reinterpret_cast<const char*>(tag.data()), tag.size());
    if (encoding != "NB11")
    {
        error = makeError(section.offset, "unsupported NativeBindings version; rebuild all Native-dependent artifacts");
        return false;
    }
    if (count == 0 || count > interop::kMaximumNativeDeclarations || count > limits.maximumEntriesPerTable ||
        count > reader.remaining() / 32)
    {
        error = makeError(section.offset, "invalid native bindings header/count");
        return false;
    }
    std::uint64_t stringBytes = 0;
    const auto text = [&](runtime::ResourceString& output, bool allowEmpty = false) -> bool
    {
        std::uint32_t size = 0;
        std::span<const std::byte> bytes;
        if (!reader.u32(size))
        {
            return false;
        }
        if ((!allowEmpty && size == 0) || size > interop::kMaximumNativeStringBytes ||
            !checkedAdd(stringBytes, size, stringBytes) || stringBytes > limits.maximumStringBytes)
        {
            return reader.fail("native binding string exceeds limits");
        }
        if (!reader.raw(size, bytes))
        {
            return false;
        }
        if (!validUtf8(bytes) || std::ranges::find(bytes, std::byte{0}) != bytes.end())
        {
            return reader.fail("native binding string is not NUL-free UTF-8");
        }
        if (bytes.empty())
        {
            output.clear();
        }
        else
        {
            output.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        }
        return true;
    };
    program.nativeBindings.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i)
    {
        interop::NativeBinding binding;
        const auto own = [&](auto& value)
        {
            using Container = std::decay_t<decltype(value)>;
            value = Container(typename Container::allocator_type(limits.memoryResource));
        };
        own(binding.provider);
        own(binding.declarationIdentity);
        own(binding.qualifiedName);
        own(binding.symbol);
        own(binding.nativeResult);
        own(binding.parameters);
        own(binding.nativeParameters);
        own(binding.lengths);
        own(binding.target);
        own(binding.releaseName);
        std::uint8_t result = 0;
        std::uint8_t registered = 0;
        std::uint8_t threading = 0;
        std::uint8_t linkage = 0;
        std::uint32_t parameters = 0;
        if (!text(binding.provider) || !text(binding.declarationIdentity) || !text(binding.qualifiedName) ||
            !text(binding.symbol) || !reader.u8(registered) || !reader.u8(threading) || !reader.u8(linkage) ||
            !reader.u8(result) || !text(binding.nativeResult) || !reader.u32(parameters))
        {
            error = reader.error();
            return false;
        }
        if (registered > 1 || threading > static_cast<std::uint8_t>(interop::NativeThreading::Concurrent) ||
            linkage < static_cast<std::uint8_t>(interop::NativeLanguageLinkage::C) ||
            linkage > static_cast<std::uint8_t>(interop::NativeLanguageLinkage::Cpp) ||
            (result > static_cast<std::uint8_t>(interop::NativeValueType::F64) &&
             !interop::nativeReturnedTextType(static_cast<interop::NativeValueType>(result))) ||
            parameters > interop::kMaximumNativeParameters || parameters > limits.maximumEntriesPerTable ||
            parameters > reader.remaining() / 5)
        {
            error = makeError(section.offset + reader.position(), "invalid native signature");
            return false;
        }
        binding.result = static_cast<interop::NativeValueType>(result);
        binding.registered = registered != 0;
        binding.threading = static_cast<interop::NativeThreading>(threading);
        binding.languageLinkage = static_cast<interop::NativeLanguageLinkage>(linkage);
        binding.parameters.reserve(parameters);
        binding.nativeParameters.reserve(parameters);
        for (std::uint32_t p = 0; p < parameters; ++p)
        {
            std::uint8_t type = 0;
            runtime::ResourceString spelling{runtime::ResourceAllocator<char>(limits.memoryResource)};
            if (!reader.u8(type) || !text(spelling))
            {
                error = reader.error();
                return false;
            }
            if (type == 0 || (type > static_cast<std::uint8_t>(interop::NativeValueType::WideText) &&
                              !interop::nativeBorrowedType(static_cast<interop::NativeValueType>(type))))
            {
                error = makeError(section.offset + reader.position(), "invalid native parameter type");
                return false;
            }
            binding.parameters.push_back(static_cast<interop::NativeValueType>(type));
            binding.nativeParameters.push_back(std::move(spelling));
        }
        std::uint32_t lengths = 0;
        if (!reader.u32(lengths))
        {
            error = reader.error();
            return false;
        }
        if (lengths > parameters || lengths > interop::kMaximumNativeParameters - parameters ||
            lengths > reader.remaining() / 9)
        {
            error = makeError(section.offset + reader.position(), "invalid native length count");
            return false;
        }
        binding.lengths.reserve(lengths);
        for (std::uint32_t index = 0; index < lengths; ++index)
        {
            interop::NativeLengthParameter length;
            own(length.nativeType);
            std::uint8_t type = 0;
            if (!reader.u16(length.position) || !reader.u16(length.source) || !reader.u8(type) ||
                !text(length.nativeType))
            {
                error = reader.error();
                return false;
            }
            length.type = static_cast<interop::NativeValueType>(type);
            if (interop::nativeLengthMaximum(length.type) == 0)
            {
                error = makeError(section.offset + reader.position(), "invalid native length type");
                return false;
            }
            binding.lengths.push_back(std::move(length));
        }
        if (!reader.u8(binding.callingConvention) || !text(binding.target, !binding.registered))
        {
            error = reader.error();
            return false;
        }
        if (interop::nativeReturnedTextType(binding.result))
        {
            std::uint8_t ownership = 0;
            std::uint8_t releaseLinkage = 0;
            if (!reader.u8(ownership) || !reader.u32(binding.maximumReturnCodeUnits) ||
                !text(binding.releaseName, true) || !reader.u8(releaseLinkage) ||
                (interop::nativeTextCounted(binding.result) && !reader.u32(binding.returnLengthParameter)))
            {
                error = reader.error();
                return false;
            }
            binding.returnOwnership = static_cast<interop::NativeReturnOwnership>(ownership);
            binding.releaseLanguageLinkage = static_cast<interop::NativeLanguageLinkage>(releaseLinkage);
            if (ownership < static_cast<std::uint32_t>(interop::NativeReturnOwnership::Borrowed) ||
                ownership > static_cast<std::uint32_t>(interop::NativeReturnOwnership::Owned) ||
                (ownership == static_cast<std::uint32_t>(interop::NativeReturnOwnership::Borrowed)
                     ? releaseLinkage != 0
                     : releaseLinkage < 1 || releaseLinkage > 2) ||
                binding.maximumReturnCodeUnits == 0 ||
                binding.maximumReturnCodeUnits > interop::kMaximumNativeReturnCodeUnits ||
                (interop::nativeTextCounted(binding.result) &&
                 binding.returnLengthParameter >= binding.parameters.size() + binding.lengths.size()))
            {
                error = makeError(section.offset + reader.position(), "invalid native return contract");
                return false;
            }
        }
        program.nativeBindings.push_back(std::move(binding));
    }
    if (!reader.finish("native bindings"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] Writer buildLinkSection(const BytecodeLinkSection& section)
{
    Writer writer;
    writer.u32(24);
    writer.u16(kBytecodeLinkContractMajorVersion);
    writer.u16(kBytecodeLinkContractMinorVersion);
    writer.u32(0);
    writer.u32(static_cast<std::uint32_t>(section.symbols.size()));
    writer.u32(static_cast<std::uint32_t>(section.unitName.size()));
    writer.u32(0);
    writer.text(section.unitName);
    for (const BytecodeLinkSymbol& symbol : section.symbols)
    {
        const std::uint64_t size =
            32ULL + symbol.provider.size() + symbol.module.size() + symbol.name.size() + symbol.interfaceBytes.size();
        writer.u32(static_cast<std::uint32_t>(size));
        writer.u32(static_cast<std::uint32_t>(symbol.kind));
        writer.u32((symbol.method ? 1U : 0U) | (static_cast<std::uint32_t>(symbol.executionKind) << 1U));
        writer.u32(symbol.targetId);
        writer.u32(static_cast<std::uint32_t>(symbol.provider.size()));
        writer.u32(static_cast<std::uint32_t>(symbol.module.size()));
        writer.u32(static_cast<std::uint32_t>(symbol.name.size()));
        writer.u32(static_cast<std::uint32_t>(symbol.interfaceBytes.size()));
        writer.text(symbol.provider);
        writer.text(symbol.module);
        writer.text(symbol.name);
        writer.raw(symbol.interfaceBytes);
    }
    return writer;
}

[[nodiscard]] std::expected<std::uint64_t, BytecodeFileError>
validatePublicFunctionsEncoding(const BytecodeProgram& program, const BytecodeFileLimits& limits)
{
    if (program.publicFunctions.empty() && program.publicNominalTypes.empty())
    {
        return 0;
    }
    if (program.publicFunctions.empty() && program.hostBindings.empty())
    {
        return std::unexpected(makeError(0, "public nominal metadata requires a public function or host import"));
    }
    if (program.publicFunctions.size() > limits.maximumEntriesPerTable ||
        program.publicNominalTypes.size() > limits.maximumEntriesPerTable)
    {
        return std::unexpected(makeError(0,
                                         "public-function metadata count exceeds the configured limit",
                                         BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    if (auto verified = verifyBytecodePublicMetadata(program); !verified)
    {
        return std::unexpected(makeError(0,
                                         "public-function metadata is invalid: " + verified.error(),
                                         BytecodeFileErrorKind::BytecodeVerificationFailed));
    }

    std::uint64_t size = 24;
    std::uint64_t textBytes = 0;
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        std::uint64_t recordSize = 28;
        for (const std::size_t textSize :
             {nominal.provider.size(), nominal.module.size(), nominal.name.size(), nominal.memberNames.size()})
        {
            if (!checkedAdd(recordSize, textSize, recordSize) || !checkedAdd(textBytes, textSize, textBytes))
            {
                return std::unexpected(makeError(0, "public nominal text exceeds the configured limit"));
            }
            if (textBytes > limits.maximumStringBytes)
            {
                return std::unexpected(makeError(0,
                                                 "public nominal text exceeds the configured limit",
                                                 BytecodeFileErrorKind::ResourceLimitExceeded));
            }
        }
        if (recordSize > std::numeric_limits<std::uint32_t>::max() || !checkedAdd(size, recordSize, size))
        {
            return std::unexpected(makeError(0, "public nominal record size overflows"));
        }
    }
    for (const BytecodePublicFunction& function : program.publicFunctions)
    {
        if (function.arguments.size() > limits.maximumEntriesPerTable)
        {
            return std::unexpected(makeError(0,
                                             "public-function argument count exceeds the configured limit",
                                             BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        std::uint64_t argumentBytes = 0;
        std::uint64_t recordSize = 52;
        if (!checkedMultiply(function.arguments.size(), 32, argumentBytes) ||
            !checkedAdd(recordSize, argumentBytes, recordSize) ||
            !checkedAdd(recordSize, function.canonicalSignature.size(), recordSize) ||
            recordSize > std::numeric_limits<std::uint32_t>::max() || !checkedAdd(size, recordSize, size) ||
            !checkedAdd(textBytes, function.canonicalSignature.size(), textBytes))
        {
            return std::unexpected(makeError(0, "public-function record exceeds the configured limit"));
        }
        if (textBytes > limits.maximumStringBytes)
        {
            return std::unexpected(makeError(0,
                                             "public-function record exceeds the configured limit",
                                             BytecodeFileErrorKind::ResourceLimitExceeded));
        }
    }
    return size;
}

[[nodiscard]] Writer buildPublicFunctionsSection(const BytecodeProgram& program)
{
    Writer writer;
    writer.u32(24);
    writer.u16(kPublicFunctionContractMajorVersion);
    const bool memberIdentities = std::ranges::any_of(program.publicNominalTypes,
                                                      [](const auto& nominal)
                                                      {
                                                          return nominal.hasMemberNames;
                                                      });
    writer.u16(memberIdentities ? kPublicFunctionContractMinorVersion : 0);
    writer.u32(0);
    writer.u32(static_cast<std::uint32_t>(program.publicNominalTypes.size()));
    writer.u32(static_cast<std::uint32_t>(program.publicFunctions.size()));
    writer.u32(0);
    for (const BytecodePublicNominalType& nominal : program.publicNominalTypes)
    {
        const std::uint64_t recordSize =
            28ULL + nominal.provider.size() + nominal.module.size() + nominal.name.size() + nominal.memberNames.size();
        writer.u32(static_cast<std::uint32_t>(recordSize));
        writer.u32(static_cast<std::uint32_t>(nominal.kind));
        writer.u32(nominal.typeId);
        writer.u32(static_cast<std::uint32_t>(nominal.provider.size()));
        writer.u32(static_cast<std::uint32_t>(nominal.module.size()));
        writer.u32(static_cast<std::uint32_t>(nominal.name.size()));
        writer.u32(memberIdentities ? (nominal.hasMemberNames ? static_cast<std::uint32_t>(nominal.memberNames.size())
                                                              : std::numeric_limits<std::uint32_t>::max())
                                    : 0);
        writer.text(nominal.provider);
        writer.text(nominal.module);
        writer.text(nominal.name);
        writer.text(nominal.memberNames);
    }
    for (const BytecodePublicFunction& function : program.publicFunctions)
    {
        const std::uint64_t recordSize = 52ULL + 32ULL * function.arguments.size() + function.canonicalSignature.size();
        writer.u32(static_cast<std::uint32_t>(recordSize));
        writer.u32(function.function);
        writer.u32(function.ownerStruct);
        writer.u32(static_cast<std::uint32_t>(function.kind));
        writeTypeMetadata(writer, function.returnType);
        writer.u32(static_cast<std::uint32_t>(function.arguments.size()));
        writer.u32(static_cast<std::uint32_t>(function.canonicalSignature.size()));
        writer.u32(static_cast<std::uint32_t>(function.executionKind));
        for (const BytecodePublicArgument& argument : function.arguments)
        {
            writer.u32(static_cast<std::uint32_t>(argument.mode));
            writer.u32(0);
            writeTypeMetadata(writer, argument.type);
        }
        writer.text(function.canonicalSignature);
    }
    return writer;
}

[[nodiscard]] std::expected<void, BytecodeFileError>
preflightEncoding(const BytecodeProgram& program,
                  const BytecodeFileLimits& limits,
                  std::span<const std::uint64_t> additionalSectionSizes = {})
{
    constexpr std::uint64_t kCoreSectionCount = 6;
    constexpr std::uint64_t kTypeMetadataSize = 24;

    if (!program.callLimits.valid())
    {
        return std::unexpected(makeError(0, "unsupported project call limits"));
    }

    std::uint64_t writtenSectionCount = 0;
    if (!checkedAdd(kCoreSectionCount, additionalSectionSizes.size(), writtenSectionCount))
    {
        return std::unexpected(makeError(0, "writer section count overflows u64"));
    }

    if (writtenSectionCount > limits.maximumSections)
    {
        return std::unexpected(makeError(
            0, "writer section count exceeds the configured limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }

    const auto requireCount = [&](std::size_t count, std::string_view table) -> std::expected<void, BytecodeFileError>
    {
        if (count <= limits.maximumEntriesPerTable)
        {
            return {};
        }
        return std::unexpected(makeError(0,
                                         std::string(table) + " count exceeds the configured limit",
                                         BytecodeFileErrorKind::ResourceLimitExceeded));
    };
    for (const auto [count, name] :
         std::array{std::pair{program.registerTypes.size(), std::string_view("register table")},
                    std::pair{program.callArguments.size(), std::string_view("call argument table")},
                    std::pair{program.fieldPathSteps.size(), std::string_view("field path table")},
                    std::pair{program.functions.size(), std::string_view("function table")},
                    std::pair{program.globalTypes.size(), std::string_view("global table")},
                    std::pair{program.stringConstants.size(), std::string_view("string table")},
                    std::pair{program.enumTypes.size(), std::string_view("enum type table")},
                    std::pair{program.structTypes.size(), std::string_view("struct type table")},
                    std::pair{program.arrayTypes.size(), std::string_view("array type table")},
                    std::pair{program.containerTypes.size(), std::string_view("container type table")},
                    std::pair{program.referenceTypes.size(), std::string_view("reference type table")}})
    {
        if (auto valid = requireCount(count, name); !valid)
        {
            return std::unexpected(valid.error());
        }
    }

    const auto add =
        [](std::uint64_t& size, std::uint64_t value, std::string_view section) -> std::expected<void, BytecodeFileError>
    {
        std::uint64_t result = 0;
        if (!checkedAdd(size, value, result))
        {
            return std::unexpected(makeError(0, std::string(section) + " section size overflows u64"));
        }
        size = result;
        return {};
    };
    const auto addProduct = [&](std::uint64_t& size, std::uint64_t count, std::uint64_t width, std::string_view section)
        -> std::expected<void, BytecodeFileError>
    {
        std::uint64_t bytes = 0;
        if (!checkedMultiply(count, width, bytes))
        {
            return std::unexpected(makeError(0, std::string(section) + " section size overflows u64"));
        }
        return add(size, bytes, section);
    };

    std::array<std::uint64_t, kCoreSectionCount> sectionSizes{};
    sectionSizes[0] = 40;

    std::uint64_t& stringsSize = sectionSizes[1];
    stringsSize = 4;
    std::uint64_t totalStringBytes = 0;
    for (const auto& value : program.stringConstants)
    {
        if (!checkedAdd(totalStringBytes, value.size(), totalStringBytes))
        {
            return std::unexpected(makeError(0, "string table exceeds the configured byte limit"));
        }
        if (totalStringBytes > limits.maximumStringBytes)
        {
            return std::unexpected(makeError(
                0, "string table exceeds the configured byte limit", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        if (auto added = add(stringsSize, 8, "strings"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = add(stringsSize, value.size(), "strings"); !added)
        {
            return std::unexpected(added.error());
        }
    }

    std::uint64_t& typesSize = sectionSizes[2];
    typesSize = 4;
    if (auto added = addProduct(typesSize, program.registerTypes.size(), kTypeMetadataSize, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = add(typesSize, 4, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    for (const BytecodeEnumType& type : program.enumTypes)
    {
        if (auto valid = requireCount(type.values.size(), "enum value table"); !valid)
        {
            return std::unexpected(valid.error());
        }
        if (auto added = add(typesSize, 24, "types"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addProduct(typesSize, type.values.size(), 8, "types"); !added)
        {
            return std::unexpected(added.error());
        }
    }
    if (auto added = add(typesSize, 4, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    for (const BytecodeStructType& type : program.structTypes)
    {
        if (!interop::validHostObjectType(type.hostObject) ||
            (type.hostObject.kind != interop::HostObjectKind::None && !type.fields.empty()))
        {
            return std::unexpected(makeError(0, "invalid opaque host object type contract"));
        }
        if (auto valid = requireCount(type.fields.size(), "struct field table"); !valid)
        {
            return std::unexpected(valid.error());
        }
        if (auto added = add(typesSize, 12, "types"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addProduct(typesSize, type.fields.size(), kTypeMetadataSize, "types"); !added)
        {
            return std::unexpected(added.error());
        }
    }
    if (auto added = add(typesSize, 4, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = addProduct(typesSize, program.arrayTypes.size(), 40, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = add(typesSize, 4, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = addProduct(typesSize, program.containerTypes.size(), 52, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = add(typesSize, 4, "types"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = addProduct(typesSize, program.referenceTypes.size(), 32, "types"); !added)
    {
        return std::unexpected(added.error());
    }

    std::uint64_t& globalsSize = sectionSizes[3];
    globalsSize = 4;
    if (auto added = addProduct(globalsSize, program.globalTypes.size(), kTypeMetadataSize, "globals"); !added)
    {
        return std::unexpected(added.error());
    }

    std::uint64_t& functionsSize = sectionSizes[4];
    functionsSize = 4;
    std::uint64_t totalInstructions = 0;
    std::uint64_t instructionBytes = 0;
    for (const BytecodeFunction& function : program.functions)
    {
        if (auto valid = requireCount(function.parameterRegisters.size(), "function parameter table"); !valid)
        {
            return std::unexpected(valid.error());
        }
        if (auto valid = requireCount(function.instructions.size(), "function instruction table"); !valid)
        {
            return std::unexpected(valid.error());
        }
        if (function.name.size() > limits.maximumStringBytes)
        {
            return std::unexpected(makeError(0,
                                             "function name exceeds the configured string byte limit",
                                             BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        if (!checkedAdd(totalInstructions, function.instructions.size(), totalInstructions))
        {
            return std::unexpected(makeError(0, "instruction table count exceeds the configured limit"));
        }
        if (totalInstructions > limits.maximumEntriesPerTable)
        {
            return std::unexpected(makeError(0,
                                             "instruction table count exceeds the configured limit",
                                             BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            const std::uint8_t recordSize = encodedBytecodeInstructionSize(instruction);
            if (recordSize == 0)
            {
                return std::unexpected(makeError(
                    0, "instruction has no COD1 opcode encoding", BytecodeFileErrorKind::ArtifactUnsupported));
            }
            if (auto added = add(instructionBytes, recordSize, "code"); !added)
            {
                return std::unexpected(added.error());
            }
        }

        std::uint64_t recordSize = kBytecodeFunctionFixedRecordBytes;
        if (auto added = add(recordSize, function.name.size(), "functions"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = addProduct(recordSize, function.parameterRegisters.size(), 4, "functions"); !added)
        {
            return std::unexpected(added.error());
        }
        if (recordSize > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(makeError(0, "function record exceeds the v1 u32 limit"));
        }
        if (auto added = add(functionsSize, 4, "functions"); !added)
        {
            return std::unexpected(added.error());
        }
        if (auto added = add(functionsSize, recordSize, "functions"); !added)
        {
            return std::unexpected(added.error());
        }
    }

    std::uint64_t decodedInstructionBytes = 0;
    if (!checkedMultiply(totalInstructions, sizeof(BytecodeInstruction), decodedInstructionBytes))
    {
        return std::unexpected(makeError(0, "decoded instruction allocation size overflows u64"));
    }
    if (decodedInstructionBytes > limits.maximumDecodedInstructionBytes)
    {
        return std::unexpected(makeError(0,
                                         "decoded instruction storage exceeds the configured limit",
                                         BytecodeFileErrorKind::ResourceLimitExceeded));
    }

    std::uint64_t& codeSize = sectionSizes[5];
    codeSize = kCodeHeaderSize;
    if (auto added = addProduct(codeSize, program.callArguments.size(), 4, "code"); !added)
    {
        return std::unexpected(added.error());
    }
    if (auto added = add(codeSize, instructionBytes, "code"); !added)
    {
        return std::unexpected(added.error());
    }

    std::uint64_t directoryBytes = 0;
    if (!checkedMultiply(writtenSectionCount, kSectionEntrySize, directoryBytes))
    {
        return std::unexpected(makeError(0, "section directory size overflows u64"));
    }
    std::uint64_t fileSize = 0;
    if (!checkedAdd(kHeaderSize, directoryBytes, fileSize) || !checkedAlignUp(fileSize, kSectionAlignment, fileSize))
    {
        return std::unexpected(makeError(0, "section directory range overflows u64"));
    }
    for (const std::uint64_t sectionSize : sectionSizes)
    {
        if (!checkedAdd(fileSize, sectionSize, fileSize) || !checkedAlignUp(fileSize, kSectionAlignment, fileSize))
        {
            return std::unexpected(makeError(0, "encoded bytecode file size overflows u64"));
        }
    }
    for (const std::uint64_t sectionSize : additionalSectionSizes)
    {
        if (!checkedAdd(fileSize, sectionSize, fileSize) || !checkedAlignUp(fileSize, kSectionAlignment, fileSize))
        {
            return std::unexpected(makeError(0, "encoded bytecode link section size overflows u64"));
        }
    }
    if (fileSize > limits.maximumFileBytes)
    {
        return std::unexpected(makeError(
            0, "bytecode file exceeds the configured size limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    if (fileSize > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(makeError(0, "bytecode file exceeds the configured size limit"));
    }
    return {};
}

[[nodiscard]] std::expected<std::vector<Section>, BytecodeFileError> buildSections(const BytecodeProgram& program,
                                                                                   const BytecodeFileLimits& limits)
{
    const auto requireCount = [&limits](std::size_t count,
                                        std::string_view table) -> std::expected<void, BytecodeFileError>
    {
        if (fitsU32(count) && count <= limits.maximumEntriesPerTable)
        {
            return {};
        }
        return std::unexpected(makeError(0,
                                         std::string(table) + " count exceeds the writer limit",
                                         count > limits.maximumEntriesPerTable
                                             ? BytecodeFileErrorKind::ResourceLimitExceeded
                                             : BytecodeFileErrorKind::ArtifactStructureInvalid));
    };

    for (const auto [count, name] :
         std::array{std::pair{program.registerTypes.size(), std::string_view("register table")},
                    std::pair{program.callArguments.size(), std::string_view("call argument table")},
                    std::pair{program.fieldPathSteps.size(), std::string_view("field path table")},
                    std::pair{program.functions.size(), std::string_view("function table")},
                    std::pair{program.globalTypes.size(), std::string_view("global table")},
                    std::pair{program.stringConstants.size(), std::string_view("string table")},
                    std::pair{program.enumTypes.size(), std::string_view("enum type table")},
                    std::pair{program.structTypes.size(), std::string_view("struct type table")},
                    std::pair{program.arrayTypes.size(), std::string_view("array type table")},
                    std::pair{program.containerTypes.size(), std::string_view("container type table")},
                    std::pair{program.referenceTypes.size(), std::string_view("reference type table")}})
    {
        if (auto result = requireCount(count, name); !result)
        {
            return std::unexpected(result.error());
        }
    }

    std::uint64_t totalInstructions = 0;
    std::uint64_t instructionBytes = 0;
    for (const BytecodeFunction& function : program.functions)
    {
        if (!fitsU32(function.parameterRegisters.size()) || !fitsU32(function.instructions.size()) ||
            function.entryOffset > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(makeError(0, "function metadata exceeds the v1 u32 limit"));
        }
        if (!checkedAdd(totalInstructions, function.instructions.size(), totalInstructions) ||
            totalInstructions > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(makeError(0, "instruction table exceeds the v1 u32 limit"));
        }
        if (totalInstructions > limits.maximumEntriesPerTable)
        {
            return std::unexpected(makeError(
                0, "instruction table exceeds the v1 u32 limit", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            const std::uint8_t recordSize = encodedBytecodeInstructionSize(instruction);
            if (recordSize == 0)
            {
                return std::unexpected(makeError(
                    0, "instruction has no COD1 opcode encoding", BytecodeFileErrorKind::ArtifactUnsupported));
            }
            if (!checkedAdd(instructionBytes, recordSize, instructionBytes))
            {
                return std::unexpected(makeError(0, "compact instruction stream size overflows u64"));
            }
        }
    }

    auto debugMap = buildDebugMapData(program, limits);
    if (!debugMap)
    {
        return std::unexpected(debugMap.error());
    }
    const bool hasDebugMap = debugMap->has_value();

    Writer metadata;
    metadata.u32(40);
    metadata.u32(program.entryFunction);
    metadata.u32(program.initializerFunction);
    metadata.u32(0);
    metadata.u16(kLitrityLanguageMajorVersion);
    metadata.u16(kLitrityLanguageMinorVersion);
    metadata.u16(kLitrityRuntimeAbiMajorVersion);
    metadata.u16(kLitrityRuntimeAbiMinorVersion);
    metadata.u32(program.callLimits.maximumCallDepth);
    metadata.u32(0);
    metadata.u64(program.callLimits.maximumStackBytes);

    Writer strings;
    strings.u32(static_cast<std::uint32_t>(program.stringConstants.size()));
    std::uint64_t totalStringBytes = 0;
    for (const auto& value : program.stringConstants)
    {
        if (!checkedAdd(totalStringBytes, value.size(), totalStringBytes))
        {
            return std::unexpected(makeError(0, "string table exceeds the v1 writer safety limit"));
        }
        if (totalStringBytes > limits.maximumStringBytes)
        {
            return std::unexpected(makeError(
                0, "string table exceeds the v1 writer safety limit", BytecodeFileErrorKind::ResourceLimitExceeded));
        }
        strings.u64(static_cast<std::uint64_t>(value.size()));
        strings.text(value);
    }

    Writer types;
    types.u32(static_cast<std::uint32_t>(program.registerTypes.size()));
    for (std::size_t index = 0; index < program.registerTypes.size(); ++index)
    {
        writeStoredType(types,
                        program.registerTypes[index],
                        program.registerEnumTypes[index],
                        program.registerStructTypes[index],
                        program.registerArrayTypes[index],
                        program.registerContainerTypes[index],
                        program.registerReferenceTypes[index]);
    }
    types.u32(static_cast<std::uint32_t>(program.enumTypes.size()));
    for (const BytecodeEnumType& type : program.enumTypes)
    {
        if (!fitsU32(type.values.size()))
        {
            return std::unexpected(makeError(0, "enum value table exceeds the v1 u32 limit"));
        }
        types.u32(encodeValueType(type.underlyingType));
        types.u32(type.isFlags ? 1U : 0U);
        types.u32(static_cast<std::uint32_t>(type.values.size()));
        types.u32(static_cast<std::uint32_t>(type.libraryKind));
        types.u64(type.knownBits);
        for (const std::uint64_t value : type.values)
        {
            types.u64(value);
        }
    }
    types.u32(static_cast<std::uint32_t>(program.structTypes.size()));
    for (const BytecodeStructType& type : program.structTypes)
    {
        if (!fitsU32(type.fields.size()))
        {
            return std::unexpected(makeError(0, "struct field table exceeds the v1 u32 limit"));
        }
        types.u32(static_cast<std::uint32_t>(type.fields.size()));
        types.u32(interop::hostObjectTypeBits(type.hostObject));
        types.u32(static_cast<std::uint32_t>(type.libraryKind));
        for (const IrTypeMetadata& field : type.fields)
        {
            writeTypeMetadata(types, field);
        }
    }
    types.u32(static_cast<std::uint32_t>(program.arrayTypes.size()));
    for (const BytecodeArrayType& type : program.arrayTypes)
    {
        writeTypeMetadata(types, type.element);
        types.u64(type.length);
        types.u32(type.dynamic ? 1U : 0U);
        types.u32(0);
    }
    types.u32(static_cast<std::uint32_t>(program.containerTypes.size()));
    for (const BytecodeContainerType& type : program.containerTypes)
    {
        types.u32(static_cast<std::uint32_t>(type.kind));
        writeTypeMetadata(types, type.key);
        writeTypeMetadata(types, type.value);
    }
    types.u32(static_cast<std::uint32_t>(program.referenceTypes.size()));
    for (const BytecodeReferenceType& type : program.referenceTypes)
    {
        writeTypeMetadata(types, type.target);
        types.u32(type.readOnly ? 1U : 0U);
        types.u32(0);
    }

    Writer globals;
    globals.u32(static_cast<std::uint32_t>(program.globalTypes.size()));
    for (std::size_t index = 0; index < program.globalTypes.size(); ++index)
    {
        writeStoredType(globals,
                        program.globalTypes[index],
                        program.globalEnumTypes[index],
                        program.globalStructTypes[index],
                        program.globalArrayTypes[index],
                        program.globalContainerTypes[index],
                        program.globalReferenceTypes[index]);
    }

    Writer functions;
    functions.u32(static_cast<std::uint32_t>(program.functions.size()));
    std::uint32_t codeOffset = 0;
    for (const BytecodeFunction& function : program.functions)
    {
        std::uint64_t parameterBytes = 0;
        std::uint64_t recordSize = 0;
        if (!checkedMultiply(function.parameterRegisters.size(), 4, parameterBytes) ||
            !checkedAdd(kBytecodeFunctionFixedRecordBytes, function.name.size(), recordSize) ||
            !checkedAdd(recordSize, parameterBytes, recordSize) ||
            recordSize > std::numeric_limits<std::uint32_t>::max())
        {
            return std::unexpected(makeError(0, "function record exceeds the v1 u32 limit"));
        }

        functions.u32(static_cast<std::uint32_t>(recordSize));
        const auto recordBegin = functions.bytes.size();
        functions.u64(static_cast<std::uint64_t>(function.name.size()));
        functions.text(function.name);
        functions.u32(static_cast<std::uint32_t>(function.entryOffset));
        functions.u32(function.firstRegister);
        functions.u32(function.registerCount);
        writeStoredType(functions,
                        function.returnType,
                        function.returnEnumType,
                        function.returnStructType,
                        function.returnArrayType,
                        function.returnContainerType,
                        kInvalidIrReferenceId);

        functions.u32(static_cast<std::uint32_t>(function.parameterRegisters.size()));
        for (const IrRegister parameter : function.parameterRegisters)
        {
            functions.u32(parameter);
        }
        functions.u32(codeOffset);
        functions.u32(static_cast<std::uint32_t>(function.instructions.size()));
        functions.u32(function.isInitializerDispatcher ? 1U : 0U);
        if (functions.bytes.size() - recordBegin != recordSize)
        {
            return std::unexpected(makeError(
                0, "serializer disagrees with the function record size", BytecodeFileErrorKind::InternalFailure));
        }

        codeOffset += static_cast<std::uint32_t>(function.instructions.size());
    }

    Writer code;
    code.u32(kCodeEncodingTag);
    code.u32(kCodeHeaderSize);
    code.u32(0);
    code.u32(static_cast<std::uint32_t>(program.callArguments.size()));
    code.u32(static_cast<std::uint32_t>(totalInstructions));
    code.u32(0);
    code.u64(instructionBytes);
    for (const IrRegister argument : program.callArguments)
    {
        code.u32(argument);
    }
    for (const BytecodeFunction& function : program.functions)
    {
        for (const BytecodeInstruction& instruction : function.instructions)
        {
            if (instruction.target != kInvalidBytecodeOffset &&
                instruction.target > std::numeric_limits<std::uint32_t>::max())
            {
                return std::unexpected(makeError(0, "instruction target exceeds the v1 u32 limit"));
            }
            if (auto written = writeCompactInstruction(code, program, instruction); !written)
            {
                return std::unexpected(written.error());
            }
        }
    }
    std::uint64_t callArgumentBytes = 0;
    std::uint64_t expectedCodeSize = 0;
    if (!checkedMultiply(program.callArguments.size(), 4, callArgumentBytes) ||
        !checkedAdd(kCodeHeaderSize, callArgumentBytes, expectedCodeSize) ||
        !checkedAdd(expectedCodeSize, instructionBytes, expectedCodeSize))
    {
        return std::unexpected(
            makeError(0, "COD1 serializer Code section size overflows u64", BytecodeFileErrorKind::InternalFailure));
    }
    if (code.bytes.size() != expectedCodeSize)
    {
        return std::unexpected(makeError(
            0, "COD1 serializer disagrees with the exact Code section size", BytecodeFileErrorKind::InternalFailure));
    }

    std::vector<Section> sections;
    sections.reserve(6U + (hasDebugMap ? 1U : 0U) +
                     (program.publicFunctions.empty() && program.publicNominalTypes.empty() ? 0U : 1U));
    sections.emplace_back(SectionId::Metadata, kRequiredSection, std::move(metadata.bytes));
    sections.emplace_back(SectionId::Strings, kRequiredSection, std::move(strings.bytes));
    sections.emplace_back(SectionId::Types, kRequiredSection, std::move(types.bytes));
    sections.emplace_back(SectionId::Globals, kRequiredSection, std::move(globals.bytes));
    sections.emplace_back(SectionId::Functions, kRequiredSection, std::move(functions.bytes));
    sections.emplace_back(SectionId::Code, kRequiredSection, std::move(code.bytes));
    if (hasDebugMap)
    {
        auto debug = buildDebugSection(**debugMap);
        if (!debug)
        {
            return std::unexpected(debug.error());
        }
        sections.emplace_back(SectionId::Debug, 0U, std::move(debug->bytes));
    }
    if (!program.publicFunctions.empty() || !program.publicNominalTypes.empty())
    {
        Writer publicFunctions = buildPublicFunctionsSection(program);
        sections.emplace_back(SectionId::PublicFunctions, 0U, std::move(publicFunctions.bytes));
    }
    if (!program.nativeBindings.empty())
    {
        auto native = buildNativeBindingsSection(program);
        sections.emplace_back(SectionId::NativeBindings, kRequiredSection, std::move(native.bytes));
    }
    if (!program.hostBindings.empty())
    {
        const auto encoded = encodeHostImports(program.hostBindings, hostEncodingLimits(limits));
        if (!encoded)
        {
            return std::unexpected(hostEncodingError(encoded.error()));
        }
        sections.emplace_back(
            SectionId::HostImports, kRequiredSection, std::vector<std::byte>(encoded->begin(), encoded->end()));
    }
    if (program.requiresConcurrency())
    {
        const auto encoded = detail::encodeConcurrency(program.functions, concurrencyEncodingLimits(limits));
        if (!encoded)
        {
            return std::unexpected(concurrencyEncodingError(encoded.error()));
        }
        sections.emplace_back(
            SectionId::Concurrency, kRequiredSection, std::vector<std::byte>(encoded->begin(), encoded->end()));
    }
    if (!program.fieldPathSteps.empty())
    {
        Writer paths;
        paths.bytes.reserve(kFieldPathHeaderSize + program.fieldPathSteps.size() * kFieldPathRecordSize);
        paths.u32(kFieldPathEncodingTag);
        paths.u16(1);
        paths.u16(0);
        paths.u32(static_cast<std::uint32_t>(program.fieldPathSteps.size()));
        paths.u32(kFieldPathRecordSize);
        for (const auto& step : program.fieldPathSteps)
        {
            paths.u32(step.fieldIndex);
            writeRange(paths, step.range());
        }
        sections.emplace_back(SectionId::FieldPaths, kRequiredSection, std::move(paths.bytes));
    }
    return sections;
}

[[nodiscard]] bool knownSection(std::uint32_t id) noexcept
{
    return id >= static_cast<std::uint32_t>(SectionId::Metadata) &&
           id <= static_cast<std::uint32_t>(SectionId::FieldPaths);
}

[[nodiscard]] bool supportedSection(std::uint32_t id, BytecodeArtifactKind kind, std::uint16_t formatMinor) noexcept
{
    switch (static_cast<SectionId>(id))
    {
    case SectionId::Metadata:
    case SectionId::Strings:
    case SectionId::Types:
    case SectionId::Globals:
    case SectionId::Functions:
    case SectionId::Code:
    case SectionId::PublicFunctions:
    case SectionId::NativeBindings:
    case SectionId::HostImports:
    case SectionId::Concurrency:
    case SectionId::FieldPaths:
        return true;
    case SectionId::Constants:
    case SectionId::Debug:
        return false;
    case SectionId::Imports:
    case SectionId::Exports:
        return kind == BytecodeArtifactKind::Library && formatMinor == kBytecodeLinkableLibraryFormatMinorVersion;
    }
    return false;
}

[[nodiscard]] std::expected<std::vector<std::byte>, BytecodeFileError> assembleFile(BytecodeArtifactKind kind,
                                                                                    std::uint16_t formatMinor,
                                                                                    std::vector<Section> sections,
                                                                                    const BytecodeFileLimits& limits)
{
    if (sections.size() > limits.maximumSections)
    {
        return std::unexpected(
            makeError(0, "section count exceeds the configured limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    const std::uint64_t tableOffset = kHeaderSize;
    std::uint64_t tableBytes = 0;
    if (!checkedMultiply(sections.size(), kSectionEntrySize, tableBytes))
    {
        return std::unexpected(makeError(0, "section table size overflow"));
    }
    std::uint64_t cursor = 0;
    if (!checkedAdd(tableOffset, tableBytes, cursor))
    {
        return std::unexpected(makeError(0, "section table range overflow"));
    }
    if (!checkedAlignUp(cursor, kSectionAlignment, cursor))
    {
        return std::unexpected(makeError(0, "section table alignment overflow"));
    }
    for (Section& section : sections)
    {
        section.offset = cursor;
        if (!checkedAdd(cursor, section.bytes.size(), cursor))
        {
            return std::unexpected(makeError(0, "bytecode file size overflow"));
        }
        if (!checkedAlignUp(cursor, kSectionAlignment, cursor))
        {
            return std::unexpected(makeError(0, "section alignment overflow"));
        }
    }
    if (cursor > limits.maximumFileBytes)
    {
        return std::unexpected(makeError(
            0, "bytecode file exceeds the writer safety limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    if (cursor > std::numeric_limits<std::size_t>::max())
    {
        return std::unexpected(makeError(0, "bytecode file exceeds the writer safety limit"));
    }

    Writer result;
    result.bytes.reserve(static_cast<std::size_t>(cursor));
    result.raw(kMagic);
    result.u16(kBytecodeFormatMajorVersion);
    result.u16(formatMinor);
    result.u16(kHeaderSize);
    result.u16(kSectionEntrySize);
    result.u32(0);
    result.u32(static_cast<std::uint32_t>(kind));
    result.u32(static_cast<std::uint32_t>(sections.size()));
    result.u64(tableOffset);
    for (const Section& section : sections)
    {
        result.u32(static_cast<std::uint32_t>(section.id));
        result.u32(section.flags);
        result.u64(section.offset);
        result.u64(section.bytes.size());
        result.u32(crc32c(section.bytes));
        result.u32(0);
    }
    if (result.bytes.size() > sections.front().offset)
    {
        return std::unexpected(
            makeError(0, "internal section layout overflow", BytecodeFileErrorKind::InternalFailure));
    }
    result.zero(static_cast<std::size_t>(sections.front().offset - result.bytes.size()));
    for (const Section& section : sections)
    {
        if (result.bytes.size() != section.offset)
        {
            return std::unexpected(
                makeError(0, "internal section offset mismatch", BytecodeFileErrorKind::InternalFailure));
        }
        result.raw(section.bytes);
        std::uint64_t aligned = 0;
        if (!checkedAlignUp(result.bytes.size(), kSectionAlignment, aligned))
        {
            return std::unexpected(makeError(0, "section padding overflow"));
        }
        result.zero(static_cast<std::size_t>(aligned - result.bytes.size()));
    }
    return std::move(result.bytes);
}

struct ParsedContainer
{
    explicit ParsedContainer(std::pmr::memory_resource* resource)
        : sections(resource)
    {
    }

    BytecodeArtifactKind kind = BytecodeArtifactKind::Executable;
    std::uint16_t formatMinor = 0;
    std::pmr::map<std::uint32_t, SectionView> sections;
};

[[nodiscard]] std::expected<ParsedContainer, BytecodeFileError> parseContainer(std::span<const std::byte> bytes,
                                                                               const BytecodeFileLimits& limits)
{
    if (bytes.size() > limits.maximumFileBytes)
    {
        return std::unexpected(makeError(
            0, "bytecode file exceeds the configured size limit", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    if (bytes.size() < kHeaderSize)
    {
        return std::unexpected(makeError(0, "bytecode file is shorter than the v1 header"));
    }

    Reader header(bytes.first(kHeaderSize));
    std::span<const std::byte> magic;
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t headerSize = 0;
    std::uint16_t sectionEntrySize = 0;
    std::uint32_t flags = 0;
    std::uint32_t encodedKind = 0;
    std::uint32_t sectionCount = 0;
    std::uint64_t sectionTableOffset = 0;
    if (!header.raw(kMagic.size(), magic) || !header.u16(major) || !header.u16(minor) || !header.u16(headerSize) ||
        !header.u16(sectionEntrySize) || !header.u32(flags) || !header.u32(encodedKind) || !header.u32(sectionCount) ||
        !header.u64(sectionTableOffset))
    {
        return std::unexpected(header.error());
    }
    if (!std::equal(magic.begin(), magic.end(), kMagic.begin(), kMagic.end()))
    {
        return std::unexpected(makeError(0, "bytecode file magic is not LITB"));
    }
    if (major != kBytecodeFormatMajorVersion)
    {
        return std::unexpected(
            makeError(4, "unsupported bytecode major version", BytecodeFileErrorKind::ArtifactUnsupported));
    }
    if (minor > kBytecodeLinkableLibraryFormatMinorVersion)
    {
        return std::unexpected(
            makeError(6, "unsupported bytecode minor version", BytecodeFileErrorKind::ArtifactUnsupported));
    }
    if (headerSize < kHeaderSize || headerSize > bytes.size())
    {
        return std::unexpected(makeError(8, "bytecode header size is invalid"));
    }
    if (sectionEntrySize < kSectionEntrySize)
    {
        return std::unexpected(makeError(10, "bytecode section entry is too small"));
    }
    if (flags != 0)
    {
        return std::unexpected(
            makeError(12, "bytecode requires unsupported header features", BytecodeFileErrorKind::ArtifactUnsupported));
    }

    BytecodeArtifactKind kind;
    if (encodedKind == static_cast<std::uint32_t>(BytecodeArtifactKind::Executable))
    {
        kind = BytecodeArtifactKind::Executable;
    }
    else if (encodedKind == static_cast<std::uint32_t>(BytecodeArtifactKind::Library))
    {
        kind = BytecodeArtifactKind::Library;
    }
    else
    {
        return std::unexpected(
            makeError(16, "bytecode artifact kind is invalid", BytecodeFileErrorKind::ArtifactUnsupported));
    }
    if (minor == kBytecodeLinkableLibraryFormatMinorVersion && kind != BytecodeArtifactKind::Library)
    {
        return std::unexpected(makeError(6, "format-1.1 link metadata is valid only for a library artifact"));
    }
    if (sectionCount == 0)
    {
        return std::unexpected(makeError(20, "bytecode section count is invalid"));
    }
    if (sectionCount > limits.maximumSections)
    {
        return std::unexpected(
            makeError(20, "bytecode section count is invalid", BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    if (sectionTableOffset < headerSize || sectionTableOffset % kSectionAlignment != 0)
    {
        return std::unexpected(makeError(24, "bytecode section table offset is invalid"));
    }

    std::uint64_t tableSize = 0;
    std::uint64_t tableEnd = 0;
    if (!checkedMultiply(sectionCount, sectionEntrySize, tableSize) ||
        !checkedAdd(sectionTableOffset, tableSize, tableEnd) || tableEnd > bytes.size())
    {
        return std::unexpected(makeError(24, "bytecode section table is outside the file"));
    }

    Reader table(bytes.subspan(static_cast<std::size_t>(sectionTableOffset), static_cast<std::size_t>(tableSize)),
                 sectionTableOffset);
    ParsedContainer result(limits.memoryResource);
    result.kind = kind;
    result.formatMinor = minor;
    std::pmr::vector<std::pair<std::uint64_t, std::uint64_t>> ranges(limits.memoryResource);
    ranges.reserve(sectionCount);
    for (std::uint32_t index = 0; index < sectionCount; ++index)
    {
        std::uint32_t id = 0;
        std::uint32_t sectionFlags = 0;
        std::uint64_t offset = 0;
        std::uint64_t size = 0;
        std::uint32_t checksum = 0;
        std::uint32_t reserved = 0;
        if (!table.u32(id) || !table.u32(sectionFlags) || !table.u64(offset) || !table.u64(size) ||
            !table.u32(checksum) || !table.u32(reserved) || !table.skip(sectionEntrySize - kSectionEntrySize))
        {
            return std::unexpected(table.error());
        }
        if (id == 0)
        {
            return std::unexpected(makeError(sectionTableOffset + static_cast<std::uint64_t>(index) * sectionEntrySize,
                                             "section id zero is reserved"));
        }
        if ((sectionFlags & ~kRequiredSection) != 0)
        {
            return std::unexpected(
                makeError(sectionTableOffset + static_cast<std::uint64_t>(index) * sectionEntrySize + 4,
                          "section has unsupported flags",
                          BytecodeFileErrorKind::ArtifactUnsupported));
        }
        if (reserved != 0)
        {
            return std::unexpected(
                makeError(sectionTableOffset + static_cast<std::uint64_t>(index) * sectionEntrySize + 28,
                          "section entry reserved field is not zero"));
        }
        std::uint64_t end = 0;
        if (offset % kSectionAlignment != 0 || offset < tableEnd || !checkedAdd(offset, size, end) ||
            end > bytes.size())
        {
            return std::unexpected(
                makeError(sectionTableOffset + static_cast<std::uint64_t>(index) * sectionEntrySize + 8,
                          "section range is invalid"));
        }
        if ((sectionFlags & kRequiredSection) != 0 && !supportedSection(id, kind, minor))
        {
            return std::unexpected(makeError(offset,
                                             knownSection(id)
                                                 ? "bytecode contains a required section unsupported by this loader"
                                                 : "bytecode contains an unknown required section",
                                             BytecodeFileErrorKind::ArtifactUnsupported));
        }
        if (result.sections.contains(id))
        {
            return std::unexpected(makeError(offset, "bytecode contains a duplicate section id"));
        }
        const std::span<const std::byte> sectionBytes =
            bytes.subspan(static_cast<std::size_t>(offset), static_cast<std::size_t>(size));
        if (crc32c(sectionBytes) != checksum)
        {
            return std::unexpected(makeError(offset, "bytecode section CRC32C does not match"));
        }
        result.sections.emplace(id,
                                SectionView{
                                    .id = id,
                                    .flags = sectionFlags,
                                    .offset = offset,
                                    .bytes = sectionBytes,
                                });
        ranges.emplace_back(offset, end);
    }

    std::sort(ranges.begin(), ranges.end());
    for (std::size_t index = 1; index < ranges.size(); ++index)
    {
        if (ranges[index].first < ranges[index - 1].second)
        {
            return std::unexpected(makeError(ranges[index].first, "bytecode sections overlap"));
        }
    }

    for (const SectionId required : {SectionId::Metadata,
                                     SectionId::Strings,
                                     SectionId::Types,
                                     SectionId::Globals,
                                     SectionId::Functions,
                                     SectionId::Code})
    {
        const auto found = result.sections.find(static_cast<std::uint32_t>(required));
        if (found == result.sections.end())
        {
            return std::unexpected(makeError(0, "bytecode is missing a required v1 section"));
        }
        if ((found->second.flags & kRequiredSection) == 0)
        {
            return std::unexpected(makeError(found->second.offset, "a required v1 section is not marked required"));
        }
    }
    const bool linkable = minor == kBytecodeLinkableLibraryFormatMinorVersion;
    for (const SectionId linkSection : {SectionId::Imports, SectionId::Exports})
    {
        const auto found = result.sections.find(static_cast<std::uint32_t>(linkSection));
        if (linkable)
        {
            if (found == result.sections.end())
            {
                return std::unexpected(makeError(0, "format-1.1 library is missing required link metadata"));
            }
            if ((found->second.flags & kRequiredSection) == 0)
            {
                return std::unexpected(
                    makeError(found->second.offset, "format-1.1 link section is not marked required"));
            }
        }
        else if (found != result.sections.end())
        {
            return std::unexpected(
                makeError(found->second.offset, "format-1.0 artifact must not contain Imports or Exports"));
        }
    }
    return result;
}

[[nodiscard]] bool parseLinkSection(const SectionView& view,
                                    bool imports,
                                    const BytecodeFileLimits& limits,
                                    BytecodeLinkSection& section,
                                    BytecodeFileError& error)
{
    Reader reader(view.bytes, view.offset);
    std::uint32_t headerSize = 0;
    std::uint16_t contractMajor = 0;
    std::uint16_t contractMinor = 0;
    std::uint32_t flags = 0;
    std::uint32_t recordCount = 0;
    std::uint32_t unitNameSize = 0;
    std::uint32_t reserved = 0;
    if (!reader.u32(headerSize) || !reader.u16(contractMajor) || !reader.u16(contractMinor) || !reader.u32(flags) ||
        !reader.u32(recordCount) || !reader.u32(unitNameSize) || !reader.u32(reserved))
    {
        error = reader.error();
        return false;
    }
    if (headerSize < 24 || headerSize > view.bytes.size() || reserved != 0)
    {
        error = makeError(view.offset, "link section header/version is invalid");
        return false;
    }
    if (contractMajor != kBytecodeLinkContractMajorVersion || contractMinor != kBytecodeLinkContractMinorVersion ||
        flags != 0)
    {
        error = makeError(
            view.offset, "link section header/version is invalid", BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (recordCount > limits.maximumEntriesPerTable)
    {
        error = makeError(
            view.offset, "link section header/version is invalid", BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }
    if (!reader.skip(headerSize - 24) || unitNameSize > reader.remaining())
    {
        error = reader.error();
        if (error.message.empty())
        {
            error = makeError(view.offset, "link unit name exceeds the section bounds");
        }
        return false;
    }
    std::span<const std::byte> unitName;
    if (!reader.raw(unitNameSize, unitName) || !validUtf8(unitName))
    {
        error = reader.error();
        if (error.message.empty())
        {
            error = makeError(view.offset + headerSize, "link unit name is not canonical UTF-8");
        }
        return false;
    }
    section.unitName = runtime::ResourceString(runtime::ResourceAllocator<char>(limits.memoryResource));
    section.symbols = runtime::ResourceVector<BytecodeLinkSymbol>(
        runtime::ResourceAllocator<BytecodeLinkSymbol>(limits.memoryResource));
    section.unitName.assign(reinterpret_cast<const char*>(unitName.data()), unitName.size());
    if (recordCount > reader.remaining() / 32U)
    {
        error = makeError(view.offset + reader.position(), "link record count exceeds the section bounds");
        return false;
    }

    section.symbols.reserve(recordCount);
    for (std::uint32_t index = 0; index < recordCount; ++index)
    {
        const std::uint64_t recordOffset = view.offset + reader.position();
        std::uint32_t recordSize = 0;
        if (!reader.u32(recordSize) || recordSize < 32 ||
            static_cast<std::uint64_t>(recordSize - 4U) > reader.remaining())
        {
            error = reader.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "link symbol record size is invalid");
            }
            return false;
        }
        std::span<const std::byte> recordBytes;
        if (!reader.raw(recordSize - 4U, recordBytes))
        {
            error = reader.error();
            return false;
        }
        Reader record(recordBytes, recordOffset + 4U);
        std::uint32_t kind = 0;
        std::uint32_t symbolFlags = 0;
        BytecodeLinkSymbol symbol;
        symbol.provider = runtime::ResourceString(runtime::ResourceAllocator<char>(limits.memoryResource));
        symbol.module = runtime::ResourceString(runtime::ResourceAllocator<char>(limits.memoryResource));
        symbol.name = runtime::ResourceString(runtime::ResourceAllocator<char>(limits.memoryResource));
        symbol.interfaceBytes =
            runtime::ResourceVector<std::byte>(runtime::ResourceAllocator<std::byte>(limits.memoryResource));
        std::uint32_t providerSize = 0;
        std::uint32_t moduleSize = 0;
        std::uint32_t nameSize = 0;
        std::uint32_t interfaceSize = 0;
        if (!record.u32(kind) || !record.u32(symbolFlags) || !record.u32(symbol.targetId) ||
            !record.u32(providerSize) || !record.u32(moduleSize) || !record.u32(nameSize) ||
            !record.u32(interfaceSize) || (symbolFlags & ~std::uint32_t{7}) != 0 || ((symbolFlags >> 1U) & 3U) > 2U)
        {
            error = record.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "link symbol record header is invalid");
            }
            return false;
        }
        symbol.kind = static_cast<BytecodeLinkSymbolKind>(kind);
        symbol.method = (symbolFlags & 1U) != 0;
        symbol.executionKind = static_cast<FunctionKind>((symbolFlags >> 1U) & 3U);
        std::uint64_t payloadSize = 0;
        for (const std::uint32_t size : {providerSize, moduleSize, nameSize, interfaceSize})
        {
            if (!checkedAdd(payloadSize, size, payloadSize))
            {
                error = makeError(recordOffset, "link symbol payload size overflows u64");
                return false;
            }
        }
        if (payloadSize != record.remaining())
        {
            error = makeError(recordOffset, "link symbol payload size is not exact");
            return false;
        }
        const auto readText = [&](std::uint32_t size, runtime::ResourceString& destination) -> bool
        {
            std::span<const std::byte> bytes;
            if (!record.raw(size, bytes) || !validUtf8(bytes))
            {
                return false;
            }
            destination.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            return true;
        };
        if (!readText(providerSize, symbol.provider) || !readText(moduleSize, symbol.module) ||
            !readText(nameSize, symbol.name))
        {
            error = record.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "link symbol identity is not canonical UTF-8");
            }
            return false;
        }
        std::span<const std::byte> interfaceBytes;
        if (!record.raw(interfaceSize, interfaceBytes) || !record.finish("link symbol record"))
        {
            error = record.error();
            return false;
        }
        symbol.interfaceBytes.assign(interfaceBytes.begin(), interfaceBytes.end());
        section.symbols.push_back(std::move(symbol));
    }
    if (!reader.finish(imports ? "Imports section" : "Exports section"))
    {
        error = reader.error();
        return false;
    }
    auto valid = validateLinkSectionEncoding(section, imports, limits);
    if (!valid)
    {
        error = valid.error();
        error.offset += view.offset;
        return false;
    }
    return true;
}

[[nodiscard]] bool parsePublicFunctionsSection(const SectionView& view,
                                               const BytecodeFileLimits& limits,
                                               BytecodeProgram& program,
                                               BytecodeFileError& error)
{
    if ((view.flags & kRequiredSection) != 0)
    {
        error = makeError(view.offset, "PublicFunctions is an optional section and must not be marked required");
        return false;
    }
    Reader reader(view.bytes, view.offset);
    std::uint32_t headerSize = 0;
    std::uint16_t contractMajor = 0;
    std::uint16_t contractMinor = 0;
    std::uint32_t flags = 0;
    std::uint32_t nominalCount = 0;
    std::uint32_t functionCount = 0;
    std::uint32_t reserved = 0;
    if (!reader.u32(headerSize) || !reader.u16(contractMajor) || !reader.u16(contractMinor) || !reader.u32(flags) ||
        !reader.u32(nominalCount) || !reader.u32(functionCount) || !reader.u32(reserved))
    {
        error = reader.error();
        return false;
    }
    if (headerSize < 24 || headerSize > view.bytes.size() || reserved != 0 || (functionCount == 0 && nominalCount == 0))
    {
        error = makeError(view.offset, "public-function section header/version is invalid");
        return false;
    }
    if (contractMajor != kPublicFunctionContractMajorVersion || contractMinor > kPublicFunctionContractMinorVersion ||
        flags != 0)
    {
        error = makeError(view.offset,
                          "public-function section header/version is invalid",
                          BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (nominalCount > limits.maximumEntriesPerTable || functionCount > limits.maximumEntriesPerTable)
    {
        error = makeError(view.offset,
                          "public-function section header/version is invalid",
                          BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }
    if (!reader.skip(headerSize - 24))
    {
        error = reader.error();
        return false;
    }

    std::uint64_t textBytes = 0;
    program.publicNominalTypes.reserve(nominalCount);
    for (std::uint32_t index = 0; index < nominalCount; ++index)
    {
        std::uint32_t recordSize = 0;
        if (!reader.u32(recordSize))
        {
            error = reader.error();
            return false;
        }
        if (recordSize < 28 || recordSize - 4U > reader.remaining())
        {
            error =
                makeError(view.offset + reader.position() - 4, "public nominal record size exceeds the section bounds");
            return false;
        }
        const std::uint64_t recordOffset = view.offset + reader.position() - 4;
        std::span<const std::byte> recordBytes;
        if (!reader.raw(recordSize - 4U, recordBytes))
        {
            error = reader.error();
            return false;
        }
        Reader record(recordBytes, recordOffset + 4);
        std::uint32_t kind = 0;
        std::uint32_t typeId = 0;
        std::uint32_t providerSize = 0;
        std::uint32_t moduleSize = 0;
        std::uint32_t nameSize = 0;
        std::uint32_t recordReserved = 0;
        if (!record.u32(kind) || !record.u32(typeId) || !record.u32(providerSize) || !record.u32(moduleSize) ||
            !record.u32(nameSize) || !record.u32(recordReserved) || (contractMinor == 0 && recordReserved != 0))
        {
            error = record.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "public nominal record is invalid");
            }
            return false;
        }
        std::uint64_t declaredText = 0;
        const bool hasMemberNames = contractMinor != 0 && recordReserved != std::numeric_limits<std::uint32_t>::max();
        const std::uint32_t memberNamesSize = hasMemberNames ? recordReserved : 0;
        if (!checkedAdd(providerSize, moduleSize, declaredText) || !checkedAdd(declaredText, nameSize, declaredText) ||
            !checkedAdd(declaredText, memberNamesSize, declaredText) || declaredText != record.remaining() ||
            !checkedAdd(textBytes, declaredText, textBytes))
        {
            error = makeError(recordOffset, "public nominal text sizes are invalid or exceed the limit");
            return false;
        }
        if (textBytes > limits.maximumStringBytes)
        {
            error = makeError(recordOffset,
                              "public nominal text sizes are invalid or exceed the limit",
                              BytecodeFileErrorKind::ResourceLimitExceeded);
            return false;
        }
        std::span<const std::byte> provider;
        std::span<const std::byte> module;
        std::span<const std::byte> name;
        std::span<const std::byte> memberNames;
        if (!record.raw(providerSize, provider) || !record.raw(moduleSize, module) || !record.raw(nameSize, name) ||
            !record.raw(memberNamesSize, memberNames) || !record.finish("public nominal record") ||
            !validUtf8(provider) || !validUtf8(module) || !validUtf8(name) || !validUtf8(memberNames))
        {
            error = record.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "public nominal text is not canonical UTF-8");
            }
            return false;
        }
        program.publicNominalTypes.push_back(BytecodePublicNominalType{
            .kind = static_cast<BytecodePublicNominalKind>(kind),
            .typeId = typeId,
            .provider = runtime::ResourceString(reinterpret_cast<const char*>(provider.data()),
                                                provider.size(),
                                                runtime::ResourceAllocator<char>(limits.memoryResource)),
            .module = runtime::ResourceString(reinterpret_cast<const char*>(module.data()),
                                              module.size(),
                                              runtime::ResourceAllocator<char>(limits.memoryResource)),
            .name = runtime::ResourceString(reinterpret_cast<const char*>(name.data()),
                                            name.size(),
                                            runtime::ResourceAllocator<char>(limits.memoryResource)),
            .memberNames = runtime::ResourceString(reinterpret_cast<const char*>(memberNames.data()),
                                                   memberNames.size(),
                                                   runtime::ResourceAllocator<char>(limits.memoryResource)),
            .hasMemberNames = hasMemberNames,
        });
    }

    program.publicFunctions.reserve(functionCount);
    for (std::uint32_t index = 0; index < functionCount; ++index)
    {
        std::uint32_t recordSize = 0;
        if (!reader.u32(recordSize))
        {
            error = reader.error();
            return false;
        }
        if (recordSize < 52 || recordSize - 4U > reader.remaining())
        {
            error = makeError(view.offset + reader.position() - 4,
                              "public-function record size exceeds the section bounds");
            return false;
        }
        const std::uint64_t recordOffset = view.offset + reader.position() - 4;
        std::span<const std::byte> recordBytes;
        if (!reader.raw(recordSize - 4U, recordBytes))
        {
            error = reader.error();
            return false;
        }
        Reader record(recordBytes, recordOffset + 4);
        BytecodePublicFunction function;
        function.canonicalSignature = runtime::ResourceString(runtime::ResourceAllocator<char>(limits.memoryResource));
        function.arguments = runtime::ResourceVector<BytecodePublicArgument>(
            runtime::ResourceAllocator<BytecodePublicArgument>(limits.memoryResource));
        std::uint32_t kind = 0;
        std::uint32_t argumentCount = 0;
        std::uint32_t signatureSize = 0;
        std::uint32_t executionKind = 0;
        if (!record.u32(function.function) || !record.u32(function.ownerStruct) || !record.u32(kind) ||
            !readTypeMetadata(record, function.returnType) || !record.u32(argumentCount) ||
            !record.u32(signatureSize) || !record.u32(executionKind) ||
            executionKind > static_cast<std::uint32_t>(FunctionKind::Generator) ||
            !countAllowed(record, argumentCount, limits, 32, "public-function argument table"))
        {
            error = record.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "public-function record is invalid");
            }
            return false;
        }
        function.kind = static_cast<BytecodePublicFunctionKind>(kind);
        function.executionKind = static_cast<FunctionKind>(executionKind);
        function.arguments.reserve(argumentCount);
        for (std::uint32_t argumentIndex = 0; argumentIndex < argumentCount; ++argumentIndex)
        {
            std::uint32_t mode = 0;
            std::uint32_t argumentReserved = 0;
            BytecodePublicArgument argument;
            if (!record.u32(mode) || !record.u32(argumentReserved) || !readTypeMetadata(record, argument.type) ||
                argumentReserved != 0)
            {
                error = record.error();
                if (error.message.empty())
                {
                    error = makeError(recordOffset, "public-function argument record is invalid");
                }
                return false;
            }
            argument.mode = static_cast<BytecodePublicArgumentMode>(mode);
            function.arguments.push_back(argument);
        }
        if (signatureSize != record.remaining() || !checkedAdd(textBytes, signatureSize, textBytes))
        {
            error = makeError(recordOffset, "public-function signature size is invalid or exceeds the limit");
            return false;
        }
        if (textBytes > limits.maximumStringBytes)
        {
            error = makeError(recordOffset,
                              "public-function signature size is invalid or exceeds the limit",
                              BytecodeFileErrorKind::ResourceLimitExceeded);
            return false;
        }
        std::span<const std::byte> signature;
        if (!record.raw(signatureSize, signature) || !record.finish("public-function record") || !validUtf8(signature))
        {
            error = record.error();
            if (error.message.empty())
            {
                error = makeError(recordOffset, "public-function signature is not canonical UTF-8");
            }
            return false;
        }
        function.canonicalSignature.assign(reinterpret_cast<const char*>(signature.data()), signature.size());
        program.publicFunctions.push_back(std::move(function));
    }
    if (!reader.finish("public-function section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] bool parseMetadataSection(const SectionView& section, BytecodeProgram& program, BytecodeFileError& error)
{
    Reader reader(section.bytes, section.offset);
    std::uint32_t recordSize = 0;
    std::uint32_t reserved = 0;
    std::uint16_t languageMajor = 0;
    std::uint16_t languageMinor = 0;
    std::uint16_t runtimeAbiMajor = 0;
    std::uint16_t runtimeAbiMinor = 0;
    if (!reader.u32(recordSize) || recordSize < 24 || recordSize > section.bytes.size() ||
        !reader.u32(program.entryFunction) || !reader.u32(program.initializerFunction) || !reader.u32(reserved) ||
        !reader.u16(languageMajor) || !reader.u16(languageMinor) || !reader.u16(runtimeAbiMajor) ||
        !reader.u16(runtimeAbiMinor))
    {
        error = reader.error();
        if (error.message.empty())
        {
            error = makeError(section.offset, "metadata record size is invalid");
        }
        return false;
    }
    if (reserved != 0)
    {
        error = makeError(section.offset + 12, "metadata reserved field is not zero");
        return false;
    }
    if (languageMajor != kLitrityLanguageMajorVersion || languageMinor > kLitrityLanguageMinorVersion)
    {
        error = makeError(section.offset + 16,
                          "bytecode requires an unsupported language version",
                          BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (runtimeAbiMajor != kLitrityRuntimeAbiMajorVersion || runtimeAbiMinor != kLitrityRuntimeAbiMinorVersion)
    {
        error = makeError(section.offset + 20,
                          "bytecode requires an unsupported runtime ABI version",
                          BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (recordSize < 40 || !reader.u32(program.callLimits.maximumCallDepth) || !reader.u32(reserved) ||
        !reader.u64(program.callLimits.maximumStackBytes) || reserved != 0 || !program.callLimits.valid())
    {
        error = makeError(section.offset + 24, "metadata call limits are invalid");
        return false;
    }
    if (!reader.skip(recordSize - 40) || !reader.finish("metadata section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] bool parseStringSection(const SectionView& section,
                                      const BytecodeFileLimits& limits,
                                      BytecodeProgram& program,
                                      BytecodeFileError& error)
{
    Reader reader(section.bytes, section.offset);
    std::uint32_t count = 0;
    if (!reader.u32(count) || !countAllowed(reader, count, limits, 8, "string table"))
    {
        error = reader.error();
        return false;
    }
    program.stringConstants.reserve(count);
    std::uint64_t totalStringBytes = 0;
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::uint64_t size = 0;
        if (!reader.u64(size))
        {
            error = reader.error();
            return false;
        }
        if (size > reader.remaining() || !checkedAdd(totalStringBytes, size, totalStringBytes))
        {
            if (reader.error().message.empty())
            {
                static_cast<void>(reader.fail("string table exceeds its section or configured byte limit"));
            }
            error = reader.error();
            return false;
        }
        if (totalStringBytes > limits.maximumStringBytes)
        {
            static_cast<void>(reader.fail("string table exceeds its section or configured byte limit",
                                          BytecodeFileErrorKind::ResourceLimitExceeded));
            error = reader.error();
            return false;
        }
        std::span<const std::byte> value;
        if (!reader.raw(static_cast<std::size_t>(size), value))
        {
            error = reader.error();
            return false;
        }
        if (!validUtf8(value))
        {
            error = makeError(section.offset + reader.position() - size, "string constant is not canonical UTF-8");
            return false;
        }
        program.stringConstants.emplace_back(reinterpret_cast<const char*>(value.data()), value.size());
    }
    if (!reader.finish("string section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] bool parseTypesSection(const SectionView& section,
                                     const BytecodeFileLimits& limits,
                                     BytecodeProgram& program,
                                     BytecodeFileError& error)
{
    Reader reader(section.bytes, section.offset);
    std::uint32_t count = 0;
    if (!reader.u32(count) || !countAllowed(reader, count, limits, 24, "register type table"))
    {
        error = reader.error();
        return false;
    }
    program.registerTypes.resize(count);
    program.registerEnumTypes.resize(count);
    program.registerStructTypes.resize(count);
    program.registerArrayTypes.resize(count);
    program.registerContainerTypes.resize(count);
    program.registerReferenceTypes.resize(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        if (!readStoredType(reader,
                            program.registerTypes[index],
                            program.registerEnumTypes[index],
                            program.registerStructTypes[index],
                            program.registerArrayTypes[index],
                            program.registerContainerTypes[index],
                            program.registerReferenceTypes[index]))
        {
            error = reader.error();
            return false;
        }
    }

    if (!reader.u32(count) || !countAllowed(reader, count, limits, 24, "enum type table"))
    {
        error = reader.error();
        return false;
    }
    program.enumTypes.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::uint32_t underlying = 0;
        std::uint32_t flags = 0;
        std::uint32_t valueCount = 0;
        std::uint32_t reserved = 0;
        std::uint64_t knownBits = 0;
        if (!reader.u32(underlying) || !reader.u32(flags) || !reader.u32(valueCount) || !reader.u32(reserved) ||
            !reader.u64(knownBits))
        {
            error = reader.error();
            return false;
        }
        ValueType underlyingType = ValueType::Invalid;
        if (!decodeValueType(underlying, underlyingType))
        {
            static_cast<void>(reader.fail("enum type record is invalid", BytecodeFileErrorKind::ArtifactUnsupported));
            error = reader.error();
            return false;
        }
        if (flags > 1 || !runtime::validLibraryEnumKind(static_cast<runtime::LibraryEnumKind>(reserved)) ||
            !countAllowed(reader, valueCount, limits, 8, "enum value table"))
        {
            if (reader.error().message.empty())
            {
                static_cast<void>(reader.fail("enum type record is invalid"));
            }
            error = reader.error();
            return false;
        }
        BytecodeEnumType type{
            .underlyingType = underlyingType,
            .values = runtime::ResourceVector<std::uint64_t>(
                runtime::ResourceAllocator<std::uint64_t>(limits.memoryResource)),
            .knownBits = knownBits,
            .isFlags = flags != 0,
            .libraryKind = static_cast<runtime::LibraryEnumKind>(reserved),
        };
        type.values.resize(valueCount);
        for (std::uint32_t value = 0; value < valueCount; ++value)
        {
            if (!reader.u64(type.values[value]))
            {
                error = reader.error();
                return false;
            }
        }
        program.enumTypes.push_back(std::move(type));
    }

    if (!reader.u32(count) || !countAllowed(reader, count, limits, 12, "struct type table"))
    {
        error = reader.error();
        return false;
    }
    program.structTypes.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::uint32_t fieldCount = 0;
        std::uint32_t hostObject = 0;
        std::uint32_t libraryKind = 0;
        if (!reader.u32(fieldCount) || !reader.u32(hostObject) || !reader.u32(libraryKind) ||
            !countAllowed(reader, fieldCount, limits, 24, "struct field table"))
        {
            error = reader.error();
            return false;
        }
        if (!interop::validHostObjectTypeBits(hostObject) ||
            !runtime::validLibraryStructKind(static_cast<runtime::LibraryStructKind>(libraryKind)))
        {
            static_cast<void>(reader.fail("invalid opaque host type contract"));
            error = reader.error();
            return false;
        }
        auto& type = program.structTypes.emplace_back();
        type.hostObject = interop::hostObjectTypeFromBits(hostObject);
        type.libraryKind = static_cast<runtime::LibraryStructKind>(libraryKind);
        type.fields =
            runtime::ResourceVector<IrTypeMetadata>(runtime::ResourceAllocator<IrTypeMetadata>(limits.memoryResource));
        type.fields.resize(fieldCount);
        for (IrTypeMetadata& field : type.fields)
        {
            if (!readTypeMetadata(reader, field))
            {
                error = reader.error();
                return false;
            }
        }
    }

    if (!reader.u32(count) || !countAllowed(reader, count, limits, 40, "array type table"))
    {
        error = reader.error();
        return false;
    }
    program.arrayTypes.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        auto& type = program.arrayTypes.emplace_back();
        std::uint32_t dynamic = 0;
        std::uint32_t reserved = 0;
        if (!readTypeMetadata(reader, type.element) || !reader.u64(type.length) || !reader.u32(dynamic) ||
            !reader.u32(reserved))
        {
            error = reader.error();
            return false;
        }
        if (dynamic > 1 || reserved != 0)
        {
            error = makeError(section.offset + reader.position() - 8, "array type record is invalid");
            return false;
        }
        type.dynamic = dynamic != 0;
    }

    if (!reader.u32(count) || !countAllowed(reader, count, limits, 52, "container type table"))
    {
        error = reader.error();
        return false;
    }
    program.containerTypes.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::uint32_t kind = 0;
        if (!reader.u32(kind))
        {
            error = reader.error();
            return false;
        }
        if (kind < static_cast<std::uint32_t>(ContainerKind::List) ||
            kind > static_cast<std::uint32_t>(ContainerKind::Matrix))
        {
            error = makeError(section.offset + reader.position() - 4, "container type kind is invalid");
            return false;
        }
        auto& type = program.containerTypes.emplace_back();
        type.kind = static_cast<ContainerKind>(kind);
        if (!readTypeMetadata(reader, type.key) || !readTypeMetadata(reader, type.value))
        {
            error = reader.error();
            return false;
        }
    }

    if (!reader.u32(count) || !countAllowed(reader, count, limits, 32, "reference type table"))
    {
        error = reader.error();
        return false;
    }
    program.referenceTypes.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        auto& type = program.referenceTypes.emplace_back();
        std::uint32_t readOnly = 0;
        std::uint32_t reserved = 0;
        if (!readTypeMetadata(reader, type.target) || !reader.u32(readOnly) || !reader.u32(reserved))
        {
            error = reader.error();
            return false;
        }
        if (readOnly > 1 || reserved != 0)
        {
            error = makeError(section.offset + reader.position() - 8, "reference type record is invalid");
            return false;
        }
        type.readOnly = readOnly != 0;
    }

    if (!reader.finish("types section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] bool parseGlobalsSection(const SectionView& section,
                                       const BytecodeFileLimits& limits,
                                       BytecodeProgram& program,
                                       BytecodeFileError& error)
{
    Reader reader(section.bytes, section.offset);
    std::uint32_t count = 0;
    if (!reader.u32(count) || !countAllowed(reader, count, limits, 24, "global table"))
    {
        error = reader.error();
        return false;
    }
    program.globalTypes.resize(count);
    program.globalEnumTypes.resize(count);
    program.globalStructTypes.resize(count);
    program.globalArrayTypes.resize(count);
    program.globalContainerTypes.resize(count);
    program.globalReferenceTypes.resize(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        if (!readStoredType(reader,
                            program.globalTypes[index],
                            program.globalEnumTypes[index],
                            program.globalStructTypes[index],
                            program.globalArrayTypes[index],
                            program.globalContainerTypes[index],
                            program.globalReferenceTypes[index]))
        {
            error = reader.error();
            return false;
        }
    }
    if (!reader.finish("globals section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

struct FunctionCodeRange
{
    std::uint32_t offset = 0;
    std::uint32_t count = 0;
};

[[nodiscard]] bool parseFunctionsSection(const SectionView& section,
                                         const BytecodeFileLimits& limits,
                                         BytecodeProgram& program,
                                         std::pmr::vector<FunctionCodeRange>& codeRanges,
                                         BytecodeFileError& error)
{
    Reader reader(section.bytes, section.offset);
    std::uint32_t count = 0;
    if (!reader.u32(count) || !countAllowed(reader, count, limits, 4, "function table"))
    {
        error = reader.error();
        return false;
    }
    program.functions.reserve(count);
    codeRanges.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index)
    {
        std::uint32_t recordSize = 0;
        if (!reader.u32(recordSize) || recordSize > reader.remaining())
        {
            if (reader.error().message.empty())
            {
                static_cast<void>(reader.fail("function record exceeds the section bounds"));
            }
            error = reader.error();
            return false;
        }
        const std::uint64_t recordOffset = section.offset + reader.position();
        std::span<const std::byte> recordBytes;
        if (!reader.raw(recordSize, recordBytes))
        {
            error = reader.error();
            return false;
        }
        Reader record(recordBytes, recordOffset);
        auto& function = program.functions.emplace_back();
        function.name = runtime::ResourceString(runtime::ResourceAllocator<char>(limits.memoryResource));
        function.parameterRegisters =
            runtime::ResourceVector<IrRegister>(runtime::ResourceAllocator<IrRegister>(limits.memoryResource));
        function.instructions = runtime::ResourceVector<BytecodeInstruction>(
            runtime::ResourceAllocator<BytecodeInstruction>(limits.memoryResource));
        std::uint64_t nameSize = 0;
        if (!record.u64(nameSize))
        {
            error = record.error();
            return false;
        }
        if (nameSize > record.remaining())
        {
            if (record.error().message.empty())
            {
                static_cast<void>(record.fail("function name exceeds its record bounds"));
            }
            error = record.error();
            return false;
        }
        if (nameSize > limits.maximumStringBytes)
        {
            static_cast<void>(
                record.fail("function name exceeds its record bounds", BytecodeFileErrorKind::ResourceLimitExceeded));
            error = record.error();
            return false;
        }
        std::span<const std::byte> name;
        if (!record.raw(static_cast<std::size_t>(nameSize), name) || !validUtf8(name))
        {
            if (record.error().message.empty())
            {
                static_cast<void>(record.fail("function name is not canonical UTF-8"));
            }
            error = record.error();
            return false;
        }
        function.name.assign(reinterpret_cast<const char*>(name.data()), name.size());
        std::uint32_t entryOffset = 0;
        IrReferenceId returnReferenceType = kInvalidIrReferenceId;
        std::uint32_t parameterCount = 0;
        FunctionCodeRange codeRange;
        if (!record.u32(entryOffset) || !record.u32(function.firstRegister) || !record.u32(function.registerCount) ||
            !readStoredType(record,
                            function.returnType,
                            function.returnEnumType,
                            function.returnStructType,
                            function.returnArrayType,
                            function.returnContainerType,
                            returnReferenceType) ||
            !record.u32(parameterCount) || !countAllowed(record, parameterCount, limits, 4, "function parameter table"))
        {
            error = record.error();
            return false;
        }
        if (returnReferenceType != kInvalidIrReferenceId)
        {
            error = makeError(recordOffset, "function return type unexpectedly contains a reference id");
            return false;
        }
        function.entryOffset = entryOffset;
        function.parameterRegisters.resize(parameterCount);
        for (IrRegister& parameter : function.parameterRegisters)
        {
            if (!record.u32(parameter))
            {
                error = record.error();
                return false;
            }
        }
        std::uint32_t initializerDispatcher = 0;
        if (!record.u32(codeRange.offset) || !record.u32(codeRange.count) || !record.u32(initializerDispatcher) ||
            !record.skip(record.remaining()) || !record.finish("function record"))
        {
            error = record.error();
            return false;
        }
        if (initializerDispatcher > 1)
        {
            error = makeError(recordOffset, "function initializer dispatcher flag is invalid");
            return false;
        }
        function.isInitializerDispatcher = initializerDispatcher != 0;
        codeRanges.push_back(codeRange);
    }
    if (!reader.finish("functions section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] bool validateCodeEncodingTag(const SectionView& section, BytecodeFileError& error)
{
    if (section.bytes.size() < sizeof(std::uint32_t))
    {
        error = makeError(section.offset, "Code section is truncated before its COD1 encoding tag");
        return false;
    }
    Reader reader(section.bytes, section.offset);
    std::uint32_t tag = 0;
    if (!reader.u32(tag))
    {
        error = reader.error();
        return false;
    }
    if (tag != kCodeEncodingTag)
    {
        error = makeError(section.offset,
                          "Code section does not use the supported COD1 encoding",
                          BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    return true;
}

[[nodiscard]] bool parseCodeSection(const SectionView& section,
                                    const BytecodeFileLimits& limits,
                                    BytecodeProgram& program,
                                    std::span<const FunctionCodeRange> codeRanges,
                                    BytecodeFileError& error)
{
    if (!validateCodeEncodingTag(section, error))
    {
        return false;
    }

    Reader reader(section.bytes, section.offset);
    std::uint32_t tag = 0;
    std::uint32_t headerSize = 0;
    std::uint32_t flags = 0;
    std::uint32_t callArgumentCount = 0;
    std::uint32_t instructionCount = 0;
    std::uint32_t reserved = 0;
    std::uint64_t instructionByteCount = 0;
    if (!reader.u32(tag) || !reader.u32(headerSize) || !reader.u32(flags) || !reader.u32(callArgumentCount) ||
        !reader.u32(instructionCount) || !reader.u32(reserved) || !reader.u64(instructionByteCount))
    {
        error = reader.error();
        return false;
    }
    if (tag != kCodeEncodingTag)
    {
        error = makeError(section.offset,
                          "Code section does not use the supported COD1 encoding",
                          BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (headerSize != kCodeHeaderSize)
    {
        error = makeError(section.offset + 4, "COD1 header size is invalid");
        return false;
    }
    if (flags != 0)
    {
        error = makeError(section.offset + 8,
                          "COD1 header requires unsupported features",
                          BytecodeFileErrorKind::ArtifactUnsupported);
        return false;
    }
    if (reserved != 0)
    {
        error = makeError(section.offset + 20, "COD1 reserved field is not zero");
        return false;
    }
    if (callArgumentCount > limits.maximumEntriesPerTable)
    {
        error = makeError(section.offset + 12,
                          "call argument table exceeds the configured limit",
                          BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }
    if (instructionCount > limits.maximumEntriesPerTable)
    {
        error = makeError(section.offset + 16,
                          "instruction table exceeds the configured limit",
                          BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }

    std::uint64_t callArgumentBytes = 0;
    std::uint64_t expectedSectionSize = 0;
    if (!checkedMultiply(callArgumentCount, 4, callArgumentBytes) ||
        !checkedAdd(kCodeHeaderSize, callArgumentBytes, expectedSectionSize) ||
        !checkedAdd(expectedSectionSize, instructionByteCount, expectedSectionSize))
    {
        error = makeError(section.offset, "COD1 section size overflows u64");
        return false;
    }
    if (expectedSectionSize != section.bytes.size())
    {
        error = makeError(section.offset + 24,
                          expectedSectionSize > section.bytes.size()
                              ? "COD1 payload exceeds the Code section bounds"
                              : "Code section has trailing bytes outside its COD1 payload");
        return false;
    }

    std::uint64_t minimumInstructionBytes = 0;
    std::uint64_t maximumInstructionBytes = 0;
    if (!checkedMultiply(instructionCount, 2, minimumInstructionBytes) ||
        !checkedMultiply(instructionCount, 35, maximumInstructionBytes) ||
        instructionByteCount < minimumInstructionBytes || instructionByteCount > maximumInstructionBytes ||
        instructionCount > instructionByteCount / 2)
    {
        error = makeError(section.offset + 24, "COD1 instruction count and byte count are inconsistent");
        return false;
    }

    std::uint64_t decodedInstructionBytes = 0;
    if (!checkedMultiply(instructionCount, sizeof(BytecodeInstruction), decodedInstructionBytes))
    {
        error = makeError(section.offset + 16, "decoded instruction allocation size overflows u64");
        return false;
    }
    if (decodedInstructionBytes > limits.maximumDecodedInstructionBytes)
    {
        error = makeError(section.offset + 16,
                          "decoded instruction storage exceeds the configured limit",
                          BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }

    if (codeRanges.size() != program.functions.size())
    {
        error = makeError(section.offset, "function code range count is inconsistent");
        return false;
    }
    std::uint64_t expectedInstructionOffset = 0;
    for (const FunctionCodeRange range : codeRanges)
    {
        std::uint64_t end = 0;
        if (range.offset != expectedInstructionOffset || !checkedAdd(range.offset, range.count, end) ||
            end > instructionCount)
        {
            error = makeError(section.offset, "function code ranges are not a contiguous partition");
            return false;
        }
        expectedInstructionOffset = end;
    }
    if (expectedInstructionOffset != instructionCount)
    {
        error = makeError(section.offset, "Code section contains unowned instructions");
        return false;
    }

    program.callArguments.resize(callArgumentCount);
    for (IrRegister& argument : program.callArguments)
    {
        if (!reader.u32(argument))
        {
            error = reader.error();
            return false;
        }
    }

    std::uint64_t instructionStreamOffset = 0;
    if (!checkedAdd(section.offset, reader.position(), instructionStreamOffset))
    {
        error = makeError(section.offset, "COD1 instruction stream offset overflows u64");
        return false;
    }
    std::span<const std::byte> instructionBytes;
    if (instructionByteCount > std::numeric_limits<std::size_t>::max() ||
        !reader.raw(static_cast<std::size_t>(instructionByteCount), instructionBytes) || !reader.finish("Code section"))
    {
        error = reader.error();
        return false;
    }

    Reader instructionReader(instructionBytes, instructionStreamOffset);
    for (std::size_t functionIndex = 0; functionIndex < codeRanges.size(); ++functionIndex)
    {
        const FunctionCodeRange range = codeRanges[functionIndex];
        BytecodeFunction& function = program.functions[functionIndex];
        function.instructions.reserve(range.count);
        for (std::uint32_t localIndex = 0; localIndex < range.count; ++localIndex)
        {
            std::uint64_t recordOffset = 0;
            if (!checkedAdd(instructionStreamOffset, instructionReader.position(), recordOffset))
            {
                error = makeError(instructionStreamOffset, "COD1 instruction offset overflows u64");
                return false;
            }
            std::uint8_t recordSize = 0;
            std::uint8_t encodedOpcode = 0;
            if (!instructionReader.u8(recordSize) || !instructionReader.u8(encodedOpcode))
            {
                error = instructionReader.error();
                return false;
            }

            if (recordSize < 2)
            {
                error = makeError(recordOffset, "instruction record size is smaller than its header");
                return false;
            }
            if (static_cast<std::size_t>(recordSize - 2U) > instructionReader.remaining())
            {
                error = makeError(recordOffset, "instruction record extends past the COD1 stream bounds");
                return false;
            }
            auto& instruction = function.instructions.emplace_back();
            if (!decodeOpcode(encodedOpcode, instruction.opcode))
            {
                error = makeError(recordOffset + 1,
                                  "instruction uses an unknown COD1 opcode",
                                  BytecodeFileErrorKind::ArtifactUnsupported);
                return false;
            }
            const std::uint8_t expectedRecordSize = encodedBytecodeInstructionSize(instruction);
            if (recordSize != expectedRecordSize)
            {
                error = makeError(recordOffset, "instruction record size does not match its COD1 opcode");
                return false;
            }

            std::span<const std::byte> payloadBytes;
            if (!instructionReader.raw(recordSize - 2U, payloadBytes))
            {
                error = instructionReader.error();
                return false;
            }
            Reader payload(payloadBytes, recordOffset + 2);
            if (!readCompactInstructionPayload(payload, instruction) || !payload.finish("instruction record"))
            {
                error = payload.error();
                return false;
            }
        }
    }
    if (!instructionReader.finish("COD1 instruction stream"))
    {
        error = instructionReader.error();
        return false;
    }
    return true;
}

[[nodiscard]] bool parseDebugSection(const SectionView& section,
                                     const BytecodeFileLimits& limits,
                                     BytecodeProgram& program,
                                     BytecodeFileError& error)
{
    // Debug is optional. An encoding this runtime does not recognize is
    // ignored after the container has already validated its range and CRC.
    if (section.bytes.size() < sizeof(std::uint32_t))
    {
        return true;
    }
    Reader tagReader(section.bytes, section.offset);
    std::uint32_t tag = 0;
    if (!tagReader.u32(tag))
    {
        error = tagReader.error();
        return false;
    }
    if (tag != kSourceMapEncodingTag)
    {
        return true;
    }

    Reader reader(section.bytes, section.offset);
    std::uint32_t headerSize = 0;
    std::uint32_t flags = 0;
    std::uint32_t functionMappingCount = 0;
    std::uint32_t instructionRunCount = 0;
    std::uint32_t reserved = 0;
    if (!reader.u32(tag) || !reader.u32(headerSize) || !reader.u32(flags))
    {
        error = reader.error();
        return false;
    }
    if (flags != 0)
    {
        return true;
    }
    if (headerSize != kSourceMapHeaderSize)
    {
        error = makeError(section.offset + 4, "SRC1 header size is invalid");
        return false;
    }
    if (!reader.u32(functionMappingCount) || !reader.u32(instructionRunCount) || !reader.u32(reserved))
    {
        error = reader.error();
        return false;
    }
    if (reserved != 0)
    {
        error = makeError(section.offset + 20, "SRC1 reserved field is not zero");
        return false;
    }
    if (functionMappingCount == 0 && instructionRunCount == 0)
    {
        error = makeError(section.offset + 12, "SRC1 contains no source mappings");
        return false;
    }
    if (functionMappingCount > limits.maximumEntriesPerTable || instructionRunCount > limits.maximumEntriesPerTable)
    {
        error = makeError(section.offset + 12,
                          "SRC1 table count exceeds the configured limit",
                          BytecodeFileErrorKind::ResourceLimitExceeded);
        return false;
    }

    std::uint64_t instructionCount = 0;
    for (const BytecodeFunction& function : program.functions)
    {
        if (!checkedAdd(instructionCount, function.instructions.size(), instructionCount))
        {
            error = makeError(section.offset, "SRC1 instruction count overflows u64");
            return false;
        }
    }
    if (functionMappingCount > program.functions.size() || instructionRunCount > instructionCount)
    {
        error = makeError(section.offset + 12, "SRC1 mapping count exceeds its target table");
        return false;
    }

    std::uint64_t minimumFunctionBytes = 0;
    std::uint64_t minimumRunBytes = 0;
    std::uint64_t minimumPayloadBytes = 0;
    if (!checkedMultiply(functionMappingCount, 21, minimumFunctionBytes) ||
        !checkedMultiply(instructionRunCount, 22, minimumRunBytes) ||
        !checkedAdd(minimumFunctionBytes, minimumRunBytes, minimumPayloadBytes) ||
        minimumPayloadBytes > reader.remaining())
    {
        error = makeError(section.offset + 12, "SRC1 mappings exceed the section bounds");
        return false;
    }

    std::uint32_t previousFunction = 0;
    for (std::uint32_t index = 0; index < functionMappingCount; ++index)
    {
        std::uint32_t delta = 0;
        SourceRange range;
        if (!readCanonicalUleb32(reader, delta, "SRC1 function-id delta") || !readRange(reader, range))
        {
            error = reader.error();
            return false;
        }
        if (!range.isValid())
        {
            error = makeError(section.offset + reader.position() - 20,
                              "SRC1 function mapping contains an invalid source range");
            return false;
        }
        std::uint64_t functionId = delta;
        if (index != 0)
        {
            if (delta == 0 || !checkedAdd(previousFunction, delta, functionId))
            {
                error =
                    makeError(section.offset + reader.position(), "SRC1 function mapping is duplicate or overflows");
                return false;
            }
        }
        if (functionId >= program.functions.size() || functionId > std::numeric_limits<std::uint32_t>::max())
        {
            error = makeError(section.offset + reader.position(), "SRC1 function mapping is out of range");
            return false;
        }
        previousFunction = static_cast<std::uint32_t>(functionId);
        program.functions[previousFunction].range = range;
    }

    std::uint64_t previousEnd = 0;
    SourceRange previousRange;
    bool hasPreviousRange = false;
    std::size_t functionIndex = 0;
    std::uint64_t functionStart = 0;
    for (std::uint32_t index = 0; index < instructionRunCount; ++index)
    {
        std::uint32_t startDelta = 0;
        std::uint32_t length = 0;
        SourceRange range;
        if (!readCanonicalUleb32(reader, startDelta, "SRC1 instruction start delta") ||
            !readCanonicalUleb32(reader, length, "SRC1 instruction run length") || !readRange(reader, range))
        {
            error = reader.error();
            return false;
        }
        if (!range.isValid())
        {
            error = makeError(section.offset + reader.position() - 20,
                              "SRC1 instruction run contains an invalid source range");
            return false;
        }
        std::uint64_t start = 0;
        std::uint64_t end = 0;
        if (length == 0 || !checkedAdd(previousEnd, startDelta, start) || !checkedAdd(start, length, end) ||
            end > instructionCount)
        {
            error = makeError(section.offset + reader.position(), "SRC1 instruction run is invalid or out of range");
            return false;
        }
        if (startDelta == 0 && hasPreviousRange && sourceRangesEqual(range, previousRange))
        {
            error = makeError(section.offset + reader.position(),
                              "adjacent SRC1 runs with the same range are non-canonical");
            return false;
        }
        for (std::uint64_t ordinal = start; ordinal < end; ++ordinal)
        {
            while (functionIndex < program.functions.size())
            {
                std::uint64_t functionEnd = 0;
                if (!checkedAdd(functionStart, program.functions[functionIndex].instructions.size(), functionEnd))
                {
                    error = makeError(section.offset,
                                      "SRC1 function instruction range overflows u64",
                                      BytecodeFileErrorKind::InternalFailure);
                    return false;
                }
                if (ordinal < functionEnd)
                {
                    break;
                }
                functionStart = functionEnd;
                ++functionIndex;
            }
            if (functionIndex >= program.functions.size())
            {
                error = makeError(section.offset,
                                  "SRC1 instruction overlay exceeds the decoded Code table",
                                  BytecodeFileErrorKind::InternalFailure);
                return false;
            }
            program.functions[functionIndex].instructions[static_cast<std::size_t>(ordinal - functionStart)].range =
                range;
        }
        previousEnd = end;
        previousRange = range;
        hasPreviousRange = true;
    }
    if (!reader.finish("SRC1 Debug section"))
    {
        error = reader.error();
        return false;
    }
    return true;
}

[[nodiscard]] std::filesystem::path temporaryPathFor(const std::filesystem::path& destination)
{
    static std::atomic<std::uint64_t> sequence{0};
    const std::uint64_t stamp = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const std::uint64_t thread = static_cast<std::uint64_t>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
    std::filesystem::path result = destination;
    result +=
        ".tmp-" + std::to_string(stamp) + "-" + std::to_string(thread) + "-" + std::to_string(sequence.fetch_add(1));
    return result;
}

} // namespace

std::expected<void, BytecodeFileError>
validateBytecodeArtifactEncoding(BytecodeArtifactKind kind, const BytecodeProgram& program, BytecodeFileLimits limits)
{
    try
    {
        const bool executable = kind == BytecodeArtifactKind::Executable;
        if (!executable && kind != BytecodeArtifactKind::Library)
        {
            return std::unexpected(makeError(0, "bytecode artifact kind is invalid"));
        }
        if (!executable && program.entryFunction != kInvalidIrFunctionId)
        {
            return std::unexpected(makeError(0, "library bytecode may not contain an entry function"));
        }
        if (!executable && (!program.publicFunctions.empty() || !program.publicNominalTypes.empty()))
        {
            return std::unexpected(makeError(0, "library bytecode may not contain runtime public-function metadata"));
        }
        for (const auto& value : program.stringConstants)
        {
            if (!validUtf8(std::as_bytes(std::span(value.data(), value.size()))))
            {
                return std::unexpected(makeError(0, "cannot encode a non-UTF-8 string constant"));
            }
        }
        for (const BytecodeFunction& function : program.functions)
        {
            if (!validUtf8(std::as_bytes(std::span(function.name.data(), function.name.size()))))
            {
                return std::unexpected(makeError(0, "cannot encode a non-UTF-8 function name"));
            }
        }
        auto publicSize = validatePublicFunctionsEncoding(program, limits);
        if (!publicSize)
        {
            return std::unexpected(publicSize.error());
        }
        auto debugMap = buildDebugMapData(program, limits);
        if (!debugMap)
        {
            return std::unexpected(debugMap.error());
        }
        std::uint64_t debugSize = 0;
        if (debugMap->has_value())
        {
            auto size = debugMapEncodedSize(**debugMap);
            if (!size)
            {
                return std::unexpected(size.error());
            }
            debugSize = *size;
        }
        std::array<std::uint64_t, 6> additional{};
        std::size_t additionalCount = 0;
        if (debugSize != 0)
        {
            additional[additionalCount++] = debugSize;
        }
        if (*publicSize != 0)
        {
            additional[additionalCount++] = *publicSize;
        }
        auto nativeSize = nativeBindingsEncodedSize(program, limits);
        if (!nativeSize)
        {
            return std::unexpected(nativeSize.error());
        }
        if (*nativeSize != 0)
        {
            additional[additionalCount++] = *nativeSize;
        }
        auto hostSize = hostImportsEncodedSize(program.hostBindings, hostEncodingLimits(limits));
        if (!hostSize)
        {
            return std::unexpected(hostEncodingError(hostSize.error()));
        }
        if (*hostSize != 0)
        {
            additional[additionalCount++] = *hostSize;
        }
        const auto concurrencySize =
            detail::concurrencyEncodedSize(program.functions, concurrencyEncodingLimits(limits));
        if (!concurrencySize)
        {
            return std::unexpected(concurrencyEncodingError(concurrencySize.error()));
        }
        if (*concurrencySize != 0)
        {
            additional[additionalCount++] = *concurrencySize;
        }
        auto fieldPathSize = fieldPathsEncodedSize(program, limits);
        if (!fieldPathSize)
        {
            return std::unexpected(fieldPathSize.error());
        }
        if (*fieldPathSize != 0)
        {
            additional[additionalCount++] = *fieldPathSize;
        }
        return preflightEncoding(program, limits, std::span<const std::uint64_t>(additional.data(), additionalCount));
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto failureKind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            failureKind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            failureKind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(failureKind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<void, BytecodeFileError> validateBytecodeArtifactEncoding(const BytecodeArtifact& artifact,
                                                                        BytecodeFileLimits limits)
{
    try
    {
        if (auto core = validateBytecodeArtifactEncoding(artifact.kind, artifact.program, limits); !core)
        {
            return std::unexpected(core.error());
        }
        if (!artifact.linkMetadata)
        {
            return {};
        }
        if (artifact.kind != BytecodeArtifactKind::Library)
        {
            return std::unexpected(makeError(0, "only a library artifact may contain link metadata"));
        }
        auto sizes = validateLinkMetadataEncoding(*artifact.linkMetadata, limits);
        if (!sizes)
        {
            return std::unexpected(sizes.error());
        }
        auto debugMap = buildDebugMapData(artifact.program, limits);
        if (!debugMap)
        {
            return std::unexpected(debugMap.error());
        }
        std::array<std::uint64_t, 7> additional{(*sizes)[0], (*sizes)[1], 0, 0, 0, 0, 0};
        std::size_t additionalCount = 2;
        auto nativeSize = nativeBindingsEncodedSize(artifact.program, limits);
        if (!nativeSize)
        {
            return std::unexpected(nativeSize.error());
        }
        if (*nativeSize != 0)
        {
            additional[additionalCount++] = *nativeSize;
        }
        auto hostSize = hostImportsEncodedSize(artifact.program.hostBindings, hostEncodingLimits(limits));
        if (!hostSize)
        {
            return std::unexpected(hostEncodingError(hostSize.error()));
        }
        if (*hostSize != 0)
        {
            additional[additionalCount++] = *hostSize;
        }
        const auto concurrencySize =
            detail::concurrencyEncodedSize(artifact.program.functions, concurrencyEncodingLimits(limits));
        if (!concurrencySize)
        {
            return std::unexpected(concurrencyEncodingError(concurrencySize.error()));
        }
        if (*concurrencySize != 0)
        {
            additional[additionalCount++] = *concurrencySize;
        }
        if (debugMap->has_value())
        {
            auto size = debugMapEncodedSize(**debugMap);
            if (!size)
            {
                return std::unexpected(size.error());
            }
            additional[additionalCount++] = *size;
        }
        auto fieldPathSize = fieldPathsEncodedSize(artifact.program, limits);
        if (!fieldPathSize)
        {
            return std::unexpected(fieldPathSize.error());
        }
        if (*fieldPathSize != 0)
        {
            additional[additionalCount++] = *fieldPathSize;
        }
        return preflightEncoding(
            artifact.program, limits, std::span<const std::uint64_t>(additional.data(), additionalCount));
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<std::vector<std::byte>, BytecodeFileError> serializeBytecodeArtifact(const BytecodeArtifact& artifact)
{
    return serializeBytecodeArtifact(artifact, BytecodeFileLimits{});
}

std::expected<std::vector<std::byte>, BytecodeFileError> serializeBytecodeArtifact(const BytecodeArtifact& artifact,
                                                                                   BytecodeFileLimits limits)
{
    try
    {
        const bool executable = artifact.kind == BytecodeArtifactKind::Executable;
        if (!executable && artifact.kind != BytecodeArtifactKind::Library)
        {
            return std::unexpected(makeError(0, "bytecode artifact kind is invalid"));
        }
        if (!executable && artifact.program.entryFunction != kInvalidIrFunctionId)
        {
            return std::unexpected(makeError(0, "library bytecode may not contain an entry function"));
        }
        if (artifact.linkMetadata)
        {
            auto verification = verifyBytecodeLinkableArtifact(artifact, limits);
            if (!verification)
            {
                return std::unexpected(
                    makeError(0,
                              "cannot serialize invalid linkable bytecode: " + verification.error().message,
                              fileErrorKind(verification.error().kind)));
            }
        }
        else
        {
            auto verification = verifyBytecodeProgram(artifact.program,
                                                      executable,
                                                      {.maximumWorkUnits = limits.verifierLimits.maximumWorkUnits,
                                                       .maximumScratchBytes = limits.verifierLimits.maximumScratchBytes,
                                                       .memoryResource = limits.memoryResource});
            if (!verification)
            {
                return std::unexpected(makeError(0,
                                                 "cannot serialize invalid bytecode: " + verification.error().message,
                                                 fileErrorKind(verification.error().kind)));
            }
        }
        auto encoding = validateBytecodeArtifactEncoding(artifact, limits);
        if (!encoding)
        {
            return std::unexpected(encoding.error());
        }
        auto sections = buildSections(artifact.program, limits);
        if (!sections)
        {
            return std::unexpected(sections.error());
        }
        std::uint16_t formatMinor = kBytecodeFormatMinorVersion;
        if (artifact.linkMetadata)
        {
            Writer imports = buildLinkSection(artifact.linkMetadata->imports);
            Writer exports = buildLinkSection(artifact.linkMetadata->exports);
            sections->emplace_back(SectionId::Imports, kRequiredSection, std::move(imports.bytes));
            sections->emplace_back(SectionId::Exports, kRequiredSection, std::move(exports.bytes));
            formatMinor = kBytecodeLinkableLibraryFormatMinorVersion;
        }
        return assembleFile(artifact.kind, formatMinor, std::move(*sections), limits);
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<BytecodeArtifact, BytecodeFileError>
deserializeBytecodeArtifactStructure(std::span<const std::byte> bytes, BytecodeFileLimits limits)
{
    try
    {
        if (!limits.memoryResource)
        {
            return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
        }
        auto container = parseContainer(bytes, limits);
        if (!container)
        {
            return std::unexpected(container.error());
        }

        BytecodeArtifact artifact;
        const auto own = [&]<class T>(runtime::ResourceVector<T>& table)
        {
            table = runtime::ResourceVector<T>(runtime::ResourceAllocator<T>(limits.memoryResource));
        };
        auto& program = artifact.program;
        own(program.registerTypes);
        own(program.registerEnumTypes);
        own(program.registerStructTypes);
        own(program.registerArrayTypes);
        own(program.registerContainerTypes);
        own(program.registerReferenceTypes);
        own(program.callArguments);
        own(program.fieldPathSteps);
        own(program.functions);
        own(program.globalTypes);
        own(program.globalEnumTypes);
        own(program.globalStructTypes);
        own(program.globalArrayTypes);
        own(program.globalContainerTypes);
        own(program.globalReferenceTypes);
        own(program.stringConstants);
        own(program.enumTypes);
        own(program.structTypes);
        own(program.arrayTypes);
        own(program.containerTypes);
        own(program.referenceTypes);
        own(program.publicNominalTypes);
        own(program.publicFunctions);
        own(program.nativeBindings);
        own(program.hostBindings);
        artifact.kind = container->kind;
        BytecodeFileError error;
        const auto section = [&](SectionId id) -> const SectionView&
        {
            return container->sections.at(static_cast<std::uint32_t>(id));
        };
        if (!parseMetadataSection(section(SectionId::Metadata), artifact.program, error) ||
            !parseStringSection(section(SectionId::Strings), limits, artifact.program, error) ||
            !parseTypesSection(section(SectionId::Types), limits, artifact.program, error) ||
            !parseGlobalsSection(section(SectionId::Globals), limits, artifact.program, error))
        {
            return std::unexpected(std::move(error));
        }

        if (container->formatMinor == kBytecodeLinkableLibraryFormatMinorVersion)
        {
            BytecodeLinkMetadata metadata;
            if (!parseLinkSection(section(SectionId::Imports), true, limits, metadata.imports, error) ||
                !parseLinkSection(section(SectionId::Exports), false, limits, metadata.exports, error) ||
                metadata.imports.unitName != metadata.exports.unitName)
            {
                if (error.message.empty())
                {
                    error = makeError(0, "Imports and Exports unit names do not match");
                }
                return std::unexpected(std::move(error));
            }
            artifact.linkMetadata = std::move(metadata);
        }

        // Establish the Code payload identity before interpreting any
        // encoding-coupled Function/Code records. In particular, never guess
        // that an obsolete fixed-112 development artifact is COD1.
        if (!validateCodeEncodingTag(section(SectionId::Code), error))
        {
            return std::unexpected(std::move(error));
        }
        std::pmr::vector<FunctionCodeRange> codeRanges(limits.memoryResource);
        if (!parseFunctionsSection(section(SectionId::Functions), limits, artifact.program, codeRanges, error) ||
            !parseCodeSection(section(SectionId::Code), limits, artifact.program, codeRanges, error))
        {
            return std::unexpected(std::move(error));
        }

        const auto fieldPaths = container->sections.find(static_cast<std::uint32_t>(SectionId::FieldPaths));
        if (fieldPaths != container->sections.end() &&
            !parseFieldPathsSection(fieldPaths->second, limits, program, error))
        {
            return std::unexpected(std::move(error));
        }

        const auto concurrency = container->sections.find(static_cast<std::uint32_t>(SectionId::Concurrency));
        if (concurrency != container->sections.end())
        {
            if ((concurrency->second.flags & kRequiredSection) == 0)
            {
                return std::unexpected(
                    makeError(concurrency->second.offset, "concurrency metadata must be a required section"));
            }
            auto decoded = detail::decodeConcurrency(
                concurrency->second.bytes, program.functions, concurrencyEncodingLimits(limits));
            if (!decoded)
            {
                return std::unexpected(concurrencyEncodingError(decoded.error(), concurrency->second.offset));
            }
        }

        const auto debug = container->sections.find(static_cast<std::uint32_t>(SectionId::Debug));
        if (debug != container->sections.end() && !parseDebugSection(debug->second, limits, artifact.program, error))
        {
            return std::unexpected(std::move(error));
        }

        const auto native = container->sections.find(static_cast<std::uint32_t>(SectionId::NativeBindings));
        if (native != container->sections.end() &&
            !parseNativeBindingsSection(native->second, limits, artifact.program, error))
        {
            return std::unexpected(std::move(error));
        }

        const auto host = container->sections.find(static_cast<std::uint32_t>(SectionId::HostImports));
        if (host != container->sections.end())
        {
            if ((host->second.flags & kRequiredSection) == 0)
            {
                return std::unexpected(makeError(host->second.offset, "host imports must be a required section"));
            }
            auto decoded = decodeHostImports(host->second.bytes, hostEncodingLimits(limits));
            if (!decoded)
            {
                return std::unexpected(hostEncodingError(decoded.error(), host->second.offset));
            }
            artifact.program.hostBindings = std::move(*decoded);
        }

        const auto publicFunctions = container->sections.find(static_cast<std::uint32_t>(SectionId::PublicFunctions));
        if (publicFunctions != container->sections.end() &&
            !parsePublicFunctionsSection(publicFunctions->second, limits, artifact.program, error))
        {
            return std::unexpected(std::move(error));
        }

        return artifact;
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<void, BytecodeFileError> verifyBytecodeArtifact(const BytecodeArtifact& artifact,
                                                              BytecodeFileLimits limits)
{
    try
    {
        const bool executable = artifact.kind == BytecodeArtifactKind::Executable;
        if (!executable && artifact.kind != BytecodeArtifactKind::Library)
        {
            return std::unexpected(
                makeError(0, "bytecode artifact kind is invalid", BytecodeFileErrorKind::BytecodeVerificationFailed));
        }
        if (executable && artifact.linkMetadata)
        {
            return std::unexpected(makeError(0,
                                             "executable bytecode must not contain library link metadata",
                                             BytecodeFileErrorKind::BytecodeVerificationFailed));
        }
        if (!executable && artifact.program.entryFunction != kInvalidIrFunctionId)
        {
            return std::unexpected(makeError(
                0, "library bytecode contains an entry function", BytecodeFileErrorKind::BytecodeVerificationFailed));
        }
        if (!executable && !artifact.program.hostBindings.empty())
        {
            return std::unexpected(makeError(0,
                                             "library bytecode contains executable-root host imports",
                                             BytecodeFileErrorKind::BytecodeVerificationFailed));
        }
        if (!executable && (!artifact.program.publicFunctions.empty() || !artifact.program.publicNominalTypes.empty()))
        {
            return std::unexpected(makeError(0,
                                             "library bytecode contains runtime public-function metadata",
                                             BytecodeFileErrorKind::BytecodeVerificationFailed));
        }

        if (artifact.linkMetadata)
        {
            auto verification = verifyBytecodeLinkableArtifact(artifact, limits);
            if (!verification)
            {
                return std::unexpected(
                    makeError(0,
                              "linkable bytecode verification failed: " + verification.error().message,
                              fileErrorKind(verification.error().kind)));
            }
        }
        else
        {
            auto verification = verifyBytecodeProgram(artifact.program,
                                                      executable,
                                                      {.maximumWorkUnits = limits.verifierLimits.maximumWorkUnits,
                                                       .maximumScratchBytes = limits.verifierLimits.maximumScratchBytes,
                                                       .memoryResource = limits.memoryResource});
            if (!verification)
            {
                return std::unexpected(makeError(0,
                                                 "bytecode verification failed: " + verification.error().message,
                                                 fileErrorKind(verification.error().kind)));
            }
        }
        return {};
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<BytecodeArtifact, BytecodeFileError> deserializeBytecodeArtifact(std::span<const std::byte> bytes,
                                                                               BytecodeFileLimits limits)
{
    try
    {
        auto artifact = deserializeBytecodeArtifactStructure(bytes, limits);
        if (!artifact)
        {
            return std::unexpected(std::move(artifact.error()));
        }
        if (auto verified = verifyBytecodeArtifact(*artifact, limits); !verified)
        {
            return std::unexpected(std::move(verified.error()));
        }
        return artifact;
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<void, BytecodeFileError> writeBytecodeArtifactFile(const std::filesystem::path& path,
                                                                 const BytecodeArtifact& artifact)
{
    return writeBytecodeArtifactFile(path, artifact, BytecodeFileLimits{});
}

std::expected<void, BytecodeFileError> writeBytecodeArtifactFile(const std::filesystem::path& path,
                                                                 const BytecodeArtifact& artifact,
                                                                 BytecodeFileLimits limits)
{
    std::filesystem::path temporary;
    const auto cleanupTemporary = [&]() noexcept
    {
        if (!temporary.empty())
        {
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
        }
    };

    try
    {
        auto bytes = serializeBytecodeArtifact(artifact, limits);
        if (!bytes)
        {
            return std::unexpected(std::move(bytes.error()));
        }

        temporary = temporaryPathFor(path);
        {
            std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
            if (!output)
            {
                cleanupTemporary();
                return std::unexpected(
                    makeError(0, "could not create temporary bytecode file", BytecodeFileErrorKind::FileIoFailure));
            }
            output.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
            output.flush();
            if (!output)
            {
                output.close();
                cleanupTemporary();
                return std::unexpected(
                    makeError(0, "could not write the complete bytecode file", BytecodeFileErrorKind::FileIoFailure));
            }
        }
        std::error_code replaceError;
        std::filesystem::rename(temporary, path, replaceError);
        if (replaceError)
        {
            cleanupTemporary();
            return std::unexpected(makeError(0,
                                             "could not install the completed bytecode file: " + replaceError.message(),
                                             BytecodeFileErrorKind::FileIoFailure));
        }
        return {};
    }
    catch (const runtime::OperationFailure& cause)
    {
        cleanupTemporary();
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        cleanupTemporary();
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        cleanupTemporary();
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        cleanupTemporary();
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<BytecodeArtifact, BytecodeFileError> readBytecodeArtifactFile(const std::filesystem::path& path,
                                                                            BytecodeFileLimits limits)
{
    try
    {
        std::error_code fileError;
        const std::uintmax_t size = std::filesystem::file_size(path, fileError);
        if (fileError)
        {
            return std::unexpected(
                makeError(0, "could not determine bytecode file size", BytecodeFileErrorKind::FileIoFailure));
        }
        if (size > limits.maximumFileBytes || size > std::numeric_limits<std::size_t>::max() ||
            size > static_cast<std::uintmax_t>(std::numeric_limits<std::streamsize>::max()))
        {
            return std::unexpected(makeError(
                0, "bytecode file exceeds the configured size limit", BytecodeFileErrorKind::ResourceLimitExceeded));
        }

        std::ifstream input(path, std::ios::binary);
        if (!input)
        {
            return std::unexpected(makeError(0, "could not open bytecode file", BytecodeFileErrorKind::FileIoFailure));
        }
        std::vector<std::byte> bytes(static_cast<std::size_t>(size));
        if (!bytes.empty())
        {
            input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        }
        if (!input || input.peek() != std::ifstream::traits_type::eof())
        {
            return std::unexpected(
                makeError(0, "could not read the complete bytecode file", BytecodeFileErrorKind::FileIoFailure));
        }
        return deserializeBytecodeArtifact(bytes, limits);
    }
    catch (const runtime::OperationFailure& cause)
    {
        auto kind = BytecodeFileErrorKind::InternalFailure;
        switch (cause.kind)
        {
        case runtime::OperationFailureKind::OutOfMemory:
            kind = BytecodeFileErrorKind::OutOfMemory;
            break;
        case runtime::OperationFailureKind::ResourceLimit:
            kind = BytecodeFileErrorKind::ResourceLimitExceeded;
            break;
        default:
            break;
        }
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<VerifiedBytecodeArtifact, BytecodeFileError>
VerifiedBytecodeArtifact::seal(std::expected<BytecodeArtifact, BytecodeFileError> decoded,
                               BytecodeFileLimits limits) noexcept
{
    if (!decoded)
    {
        return std::unexpected(std::move(decoded.error()));
    }
    try
    {
        auto owner = std::allocate_shared<BytecodeArtifact>(
            runtime::ResourceAllocator<BytecodeArtifact>(limits.memoryResource), std::move(*decoded));
        limits.verifierLimits.memoryResource = limits.memoryResource;
        return VerifiedBytecodeArtifact(std::move(owner), limits.verifierLimits);
    }
    catch (const runtime::OperationFailure& cause)
    {
        const auto kind = cause.kind == runtime::OperationFailureKind::OutOfMemory ? BytecodeFileErrorKind::OutOfMemory
                          : cause.kind == runtime::OperationFailureKind::ResourceLimit
                              ? BytecodeFileErrorKind::ResourceLimitExceeded
                              : BytecodeFileErrorKind::InternalFailure;
        return std::unexpected(exceptionFallbackError(kind));
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::OutOfMemory));
    }
    catch (const std::length_error&)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::ResourceLimitExceeded));
    }
    catch (...)
    {
        return std::unexpected(exceptionFallbackError(BytecodeFileErrorKind::InternalFailure));
    }
}

std::expected<VerifiedBytecodeArtifact, BytecodeFileError>
VerifiedBytecodeArtifact::decode(std::span<const std::byte> bytes, BytecodeFileLimits limits) noexcept
{
    return seal(deserializeBytecodeArtifact(bytes, limits), limits);
}

std::expected<VerifiedBytecodeArtifact, BytecodeFileError>
VerifiedBytecodeArtifact::read(const std::filesystem::path& path, BytecodeFileLimits limits) noexcept
{
    return seal(readBytecodeArtifactFile(path, limits), limits);
}

} // namespace litrity
