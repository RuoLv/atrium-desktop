// Binary little-endian named-pipe protocol shared by AtriumIndexer service and Atrium core client.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace atrium::index {

inline constexpr wchar_t kIndexerPipeName[] = L"\\\\.\\pipe\\AtriumIndexer";
inline constexpr wchar_t kIndexerServiceName[] = L"AtriumIndexer";
inline constexpr wchar_t kIndexerServiceDisplayName[] = L"Atrium 增强搜索";

inline constexpr uint32_t kWireHeaderVersion = 1u;
inline constexpr uint32_t kProtocolVersionV1 = 1u;
inline constexpr uint32_t kProtocolVersion = 2u;
// Bumped whenever indexer behavior changes; parsed by native/indexer/CMakeLists.txt for VERSIONINFO.
inline constexpr uint32_t kIndexerBuild = 5u;
inline constexpr uint32_t kMaxQueryResults = 200u;
inline constexpr uint32_t kMaxQueryTextChars = 4096u;
inline constexpr uint32_t kMaxPathChars = 32768u;
inline constexpr size_t kMaxWireMessageBytes = 4u * 1024u * 1024u;

inline constexpr uint32_t kItemFlagFolder = 1u << 0;
inline constexpr uint32_t kQueryFlagSortNewest = 1u << 0;

// Exact non-admin client access rights: read/write without FILE_CREATE_PIPE_INSTANCE (0x0004).
inline constexpr DWORD kIndexerPipeClientAccess = FILE_GENERIC_READ | FILE_WRITE_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES;

enum class MessageType : uint16_t {
    QueryRequest = 1,
    StatusRequest = 2,
    OpenedRequest = 3,
    ClientHello = 4,
    QueryReply = 101,
    StatusReply = 102,
};

enum class IndexerState : uint32_t {
    Idle = 0,
    Indexing = 1,
    Ready = 2,
};

struct QueryRequestMsg {
    uint32_t requestId = 0;
    uint32_t maxResults = 50;
    uint32_t flags = 0;
    std::wstring text;
};

struct QueryReplyItem {
    uint32_t flags = 0;
    uint64_t size = 0;
    uint64_t lastWrite = 0;
    std::wstring fullPath;
};

struct QueryReplyMsg {
    uint32_t requestId = 0;
    uint64_t totalMatches = 0;
    std::vector<QueryReplyItem> items;
};

struct ClientHelloMsg {
    uint32_t protocolVersion = kProtocolVersion;
};

struct OpenedRequestMsg {
    std::wstring path;
};

struct StatusReplyMsg {
    IndexerState state = IndexerState::Idle;
    uint32_t volumes = 0;
    uint64_t files = 0;
    uint32_t lastError = 0;
    uint32_t protocolVersion = kProtocolVersion;
    uint32_t serviceBuild = kIndexerBuild;
};

// Protected DACL: SYSTEM + Administrators full, INTERACTIVE + Authenticated Users read/write (no create-instance).
std::wstring BuildIndexerPipeSddl();

// Client-side check: confirms the connected pipe server process runs as NT AUTHORITY\SYSTEM.
bool VerifyPipeServerIsSystem(HANDLE pipeHandle);

// Reads the indexer build number from an AtriumIndexer.exe VERSIONINFO resource (0 if absent/unreadable).
uint32_t ReadIndexerBuildFromExecutable(std::wstring_view exePath);

// Little-endian binary serialization with strict bounds checking.
bool EncodeQueryRequest(const QueryRequestMsg& msg, std::vector<uint8_t>& out);
bool EncodeStatusRequest(std::vector<uint8_t>& out);
bool EncodeOpenedRequest(const OpenedRequestMsg& msg, std::vector<uint8_t>& out);
bool EncodeClientHello(const ClientHelloMsg& msg, std::vector<uint8_t>& out);
bool EncodeQueryReply(const QueryReplyMsg& msg, std::vector<uint8_t>& out);
bool EncodeStatusReply(const StatusReplyMsg& msg, std::vector<uint8_t>& out, uint32_t wireProtocol = kProtocolVersion);

bool PeekMessageType(const uint8_t* data, size_t size, MessageType& typeOut);
bool DecodeQueryRequest(const uint8_t* data, size_t size, QueryRequestMsg& out);
bool DecodeStatusRequest(const uint8_t* data, size_t size);
bool DecodeOpenedRequest(const uint8_t* data, size_t size, OpenedRequestMsg& out);
bool DecodeClientHello(const uint8_t* data, size_t size, ClientHelloMsg& out);
bool DecodeQueryReply(const uint8_t* data, size_t size, QueryReplyMsg& out);
bool DecodeStatusReply(const uint8_t* data, size_t size, StatusReplyMsg& out);

// Overlapped message-mode pipe I/O helpers usable by both server and client.
bool SendPipeMessage(HANDLE pipe, OVERLAPPED& ov, HANDLE stopEvent, DWORD timeoutMs, const std::vector<uint8_t>& msg, DWORD* errorOut = nullptr);
bool ReceivePipeMessage(HANDLE pipe, OVERLAPPED& ov, HANDLE stopEvent, DWORD timeoutMs, std::vector<uint8_t>& msgOut, DWORD* errorOut = nullptr);

} // namespace atrium::index
