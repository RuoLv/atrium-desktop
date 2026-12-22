// A per-user snapshot of the running WSL distributions. The system indexer never opens WSL paths.
#pragma once

#include "volume_store.h"
#include "shell/file_search.h"

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace atrium::filesearch::wsl {

using Snapshot = std::vector<index::VolumeStore>;

std::vector<std::wstring> RunningNames(std::string_view output);
bool AppendHome(Snapshot& stores, std::wstring_view distribution, std::string_view output);
Snapshot ReadHomes(HANDLE stop);
void AddResults(const Snapshot& homes, std::wstring_view text, size_t limit, bool newest, std::vector<Result>& results, uint64_t& total);

} // namespace atrium::filesearch::wsl
