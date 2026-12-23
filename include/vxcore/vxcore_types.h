#ifndef VXCORE_TYPES_H
#define VXCORE_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) || defined(_WIN64)
#ifdef VXCORE_BUILD_DLL
#define VXCORE_API __declspec(dllexport)
#elif defined(VXCORE_SHARED)
#define VXCORE_API __declspec(dllimport)
#else
#define VXCORE_API
#endif
#else
#if defined(__GNUC__) && __GNUC__ >= 4
#define VXCORE_API __attribute__((visibility("default")))
#else
#define VXCORE_API
#endif
#endif

typedef enum {
  VXCORE_OK = 0,
  VXCORE_ERR_INVALID_PARAM = 1,
  VXCORE_ERR_NULL_POINTER = 2,
  VXCORE_ERR_OUT_OF_MEMORY = 3,
  VXCORE_ERR_NOT_FOUND = 4,
  VXCORE_ERR_ALREADY_EXISTS = 5,
  VXCORE_ERR_IO = 6,
  VXCORE_ERR_DATABASE = 7,
  VXCORE_ERR_JSON_PARSE = 8,
  VXCORE_ERR_JSON_SERIALIZE = 9,
  VXCORE_ERR_INVALID_STATE = 10,
  VXCORE_ERR_NOT_INITIALIZED = 11,
  VXCORE_ERR_ALREADY_INITIALIZED = 12,
  VXCORE_ERR_PERMISSION_DENIED = 13,
  VXCORE_ERR_UNSUPPORTED = 14,
  VXCORE_ERR_NOT_IMPLEMENTED = 15,
  VXCORE_ERR_BUFFER_NOT_FOUND = 16,
  VXCORE_ERR_WORKSPACE_NOT_FOUND = 17,
  VXCORE_ERR_FILE_CHANGED_OUTSIDE = 18,
  VXCORE_ERR_BUFFER_ALREADY_OPEN = 19,
  VXCORE_ERR_CANCELLED = 20,
  VXCORE_ERR_SYNC_IN_PROGRESS = 21,
  VXCORE_ERR_SYNC_CONFLICT = 22,
  VXCORE_ERR_SYNC_AUTH_FAILED = 23,
  VXCORE_ERR_SYNC_NETWORK = 24,
  VXCORE_ERR_SYNC_NOT_ENABLED = 25,
  VXCORE_ERR_UNKNOWN_BACKEND = 26,
  VXCORE_ERR_GIT_INIT_FAILED = 27,
  VXCORE_ERR_MISSING_CREDENTIALS = 28,
  VXCORE_ERR_READ_ONLY = 29,
  VXCORE_ERR_PERMUTATION_MISMATCH = 30,
  // Node is indexed in metadata but its content no longer exists on disk (bundled notebook).
  VXCORE_ERR_NODE_NOT_EXISTS = 31,
  VXCORE_ERR_ENCRYPTION_LOCKED = 32,
  VXCORE_ERR_ENCRYPTION_AUTH_FAILED = 33,
  VXCORE_ERR_ENCRYPTION_FORMAT = 34,
  VXCORE_ERR_ENCRYPTION_RECOVERY_REQUIRED = 35,
  // The local sync state cannot be inspected for encryption-key conflicts.
  VXCORE_ERR_ENCRYPTION_SYNC_STATE = 36,
  // An incomplete/conflicting note-body/link-metadata transaction needs guarded recovery.
  VXCORE_ERR_NOTE_LINK_RECOVERY_REQUIRED = 37,
  VXCORE_ERR_BUSY = 38,
  // A create/rename published a file and could not establish a clean rollback.
  VXCORE_ERR_MUTATION_RECOVERY_REQUIRED = 39,
  // An offline intent needs recovery. This call left no published note change.
  VXCORE_ERR_INTENT_RECOVERY_REQUIRED = 40,
  VXCORE_ERR_UNKNOWN = 999
} VxCoreError;

// Borrowed UTF-8 root, valid only during the call. Return 1 after reserving it,
// 0 if busy. The host retains ownership through context destruction. Calls may
// repeat for a root and can run on worker threads; do not reenter the context.
typedef int (*VxCoreNotebookAdmission)(const char *root, void *userdata);

// All arguments are borrowed for this call only. Pass the canonical UTF-8 URL to
// set_url synchronously, or omit the call for an invalid URL. No credentials or
// Git remotes are supplied. This never changes notebook or transport settings.
typedef void (*VxCoreDavUrlNormalizer)(const char *backend, const char *url,
                                       void (*set_url)(const char *, void *), void *data);

// Runtime-only, leaf-first bounded DER chain (16 certificates / 1 MiB total).
// Only VXCORE_OK accepts trust. Hostname checks remain independently enabled.
// Pointers are borrowed only during this callback, which must not reenter core.
typedef VxCoreError (*VxCoreSyncTlsVerifier)(const char *host, const uint8_t *const *der,
                                           const uint64_t *lengths, uint64_t count,
                                           void *userdata);

typedef enum { VXCORE_NOTEBOOK_BUNDLED = 0, VXCORE_NOTEBOOK_RAW = 1 } VxCoreNotebookType;

typedef enum {
  VXCORE_BUFFER_NORMAL = 0,
  VXCORE_BUFFER_FILE_MISSING = 1,
  VXCORE_BUFFER_FILE_CHANGED = 2,
  VXCORE_BUFFER_SAVE_FAILED = 3
} VxCoreBufferState;

// Source-specified override; UNSPECIFIED preserves the editor's existing output.
typedef enum {
  VXCORE_LINE_ENDING_UNSPECIFIED = 0,
  VXCORE_LINE_ENDING_LF = 1,
  VXCORE_LINE_ENDING_CRLF = 2,
  VXCORE_LINE_ENDING_CR = 3
} VxCoreLineEnding;

typedef enum { VXCORE_DATA_APP = 0, VXCORE_DATA_LOCAL = 1 } VxCoreDataLocation;

typedef struct VxCoreContext *VxCoreContextHandle;
typedef struct VxCoreBufferSave *VxCoreBufferSaveHandle;

// Load appends zero or more binary chunks to sink. No chunks means empty content.
// NULL data is valid only with size zero. A sink error remains fatal even if ignored.
// All byte pointers and the sink are borrowed for the callback duration only.
// Callbacks must not reenter vxcore; save/destroy may run on a consumer worker.
typedef VxCoreError (*VxCoreBufferContentSink)(void *sink_userdata, const void *data, size_t size);
typedef VxCoreError (*VxCoreBufferContentLoad)(void *userdata, VxCoreBufferContentSink sink,
                                             void *sink_userdata);
typedef VxCoreError (*VxCoreBufferContentSave)(void *userdata, const void *data, size_t size);
typedef void (*VxCoreBufferContentDestroy)(void *userdata);

typedef struct {
  void *userdata;
  VxCoreBufferContentLoad load;
  VxCoreBufferContentSave save;
  VxCoreBufferContentDestroy destroy;
} VxCoreBufferContentCallbacks;

typedef struct {
  uint32_t major;
  uint32_t minor;
  uint32_t patch;
} VxCoreVersion;

typedef struct {
  VxCoreError code;
  const char *message;
} VxCoreResult;

typedef void (*VxCoreEventCallback)(const char *event_name, const char *json_data, void *userdata);

#ifdef __cplusplus
}
#endif

// C++ only types
#ifdef __cplusplus
namespace vxcore {
enum class NodeType { File, Folder };
}  // namespace vxcore
#endif

#endif
