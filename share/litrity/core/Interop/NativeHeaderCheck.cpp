#include "Interop/NativeHeaderCheck.h"
#include "Runtime/UnicodeCore.h"
#include "Support/PathEncoding.h"

#include <new>
#include <stdexcept>
#include <utility>

namespace litrity::interop
{
namespace
{

bool validText(std::string_view text)
{
    return text.find('\0') == std::string_view::npos && text.find('\r') == std::string_view::npos &&
           text.find('\n') == std::string_view::npos && unicode::isValidUtf8(text);
}

bool validAbsolutePath(const std::filesystem::path& path)
{
    return !path.empty() && path.is_absolute() && validText(pathToUtf8(path));
}

} // namespace

std::expected<std::filesystem::path, NativeHeaderError>
resolveNativeHeaderPath(const std::filesystem::path& manifestPath, std::string_view configuredPath) noexcept
{
    try
    {
        if (!validAbsolutePath(manifestPath) || !manifestPath.has_filename() || configuredPath.empty() ||
            !validText(configuredPath))
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath, .detail = {}});
        }
        const auto path = pathFromUtf8(configuredPath);
        // Reject Windows drive-relative/root-relative inputs rather than letting
        // filesystem concatenation silently use per-drive or current-drive CWD.
        if (!path.is_absolute() && (path.has_root_name() || path.has_root_directory()))
        {
            return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath, .detail = {}});
        }
        return path.is_absolute() ? path : manifestPath.parent_path() / path;
        // Do not lexically erase '..': that can change traversal through a
        // symlink/junction. The OS/Clang resolves the actual requested path.
    }
    catch (const std::bad_alloc&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::OutOfMemory, .detail = {}});
    }
    catch (const std::length_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::ResourceLimitExceeded, .detail = {}});
    }
    catch (const std::filesystem::filesystem_error&)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InvalidPath, .detail = {}});
    }
    catch (...)
    {
        return std::unexpected(NativeHeaderError{.kind = NativeHeaderErrorKind::InternalFailure, .detail = {}});
    }
}

} // namespace litrity::interop
