#include "netdisk-cpp/service/generic/transfer/BatchDownloadService.hpp"

#include <utility>

#include <boost/json.hpp>

#include <openssl/evp.h>

namespace netdisk::service::transfer
{
    auto batchRestoreScript(const BatchDownloadManifest& manifest) -> std::string
    {
        namespace json = boost::json;
        json::array files, directories;
        for (const auto& file : manifest.files_)
            files.emplace_back(json::object{
                {"alias",                          file.alias_},
                { "path",                  file.relative_path_},
                { "size", std::to_string(file.snapshot_.size_)}
            });
        for (const auto& dir : manifest.directories_)
            directories.emplace_back(dir);
        const auto data = json::serialize(json::object{
            {      "files",       std::move(files)},
            {"directories", std::move(directories)}
        });
        std::string encoded(4 * ((data.size() + 2) / 3) + 1, '\0');
        const auto n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(encoded.data()),
                                       reinterpret_cast<const unsigned char*>(data.data()),
                                       static_cast<int>(data.size()));
        if (n < 0)
            throw std::runtime_error("Unable to encode restore manifest");
        encoded.resize(static_cast<std::size_t>(n));
        // Only the Base64 payload varies. Never interpret remote names as PowerShell code.
        return "$data = '" + encoded + R"ps('
$ErrorActionPreference = 'Stop'
$manifest = [Text.Encoding]::UTF8.GetString([Convert]::FromBase64String($data)) | ConvertFrom-Json
$root = [IO.Path]::GetFullPath($PSScriptRoot)
$prefix = $root.TrimEnd([char[]]'\/') + [IO.Path]::DirectorySeparatorChar
$source = @{}
$targets = @{}
function Resolve-BatchTarget([string]$name) {
    if ([IO.Path]::IsPathRooted($name) -or $name.Contains('\') -or $name.Contains(':')) { throw 'Invalid path' }
    $path = $root
    foreach ($part in $name.Split('/')) {
        if (!$part -or $part -eq '.' -or $part -eq '..' -or $part.EndsWith(' ') -or $part.EndsWith('.')) { throw 'Invalid name' }
        $path = [IO.Path]::GetFullPath([IO.Path]::Combine($path, $part))
        if (!$path.StartsWith($prefix, [StringComparison]::OrdinalIgnoreCase)) { throw 'Invalid destination' }
        if ((Test-Path -LiteralPath $path) -and ([IO.File]::GetAttributes($path) -band [IO.FileAttributes]::ReparsePoint)) { throw "Linked path: $path" }
    }
    return $path
}
foreach ($file in $manifest.files) {
    if ($file.alias -notmatch '^[0-9]+(\.[A-Za-z0-9_-]+)?$') { throw 'Invalid alias' }
    $path = Resolve-BatchTarget $file.alias
    if (![IO.File]::Exists($path) -or ([IO.FileInfo]::new($path)).Length -ne [long]$file.size) { throw "Missing or incomplete: $path" }
    $source.Add($path, $true)
}
foreach ($dir in $manifest.directories) {
    $path = Resolve-BatchTarget $dir
    if ([IO.File]::Exists($path) -and !$source.ContainsKey($path)) { throw "Directory conflict: $path" }
    $targets.Add($path, $true)
}
foreach ($file in $manifest.files) {
    $path = Resolve-BatchTarget $file.path
    if ((Test-Path -LiteralPath $path) -and !$source.ContainsKey($path)) { throw "Already exists: $path" }
    $targets.Add($path, $true)
}
# Stage by rename to handle cycles such as 1.txt -> 2.txt -> 1.txt.
$stage = [IO.Path]::Combine($root, [Guid]::NewGuid().ToString('N'))
if (Test-Path -LiteralPath $stage) { throw 'Staging conflict' }
[void][IO.Directory]::CreateDirectory($stage)
try {
    foreach ($file in $manifest.files) {
        [IO.File]::Move((Resolve-BatchTarget $file.alias), [IO.Path]::Combine($stage, $file.alias))
    }
    foreach ($dir in $manifest.directories) {
        [void][IO.Directory]::CreateDirectory((Resolve-BatchTarget $dir))
    }
    foreach ($file in $manifest.files) {
        [IO.File]::Move([IO.Path]::Combine($stage, $file.alias), (Resolve-BatchTarget $file.path))
    }
    [IO.Directory]::Delete($stage, $false)
} catch {
    Write-Warning "Restore interrupted. Remaining staged files: $stage"
    throw
}
)ps";
    }
} // namespace netdisk::service::transfer
