#ifndef VR_TEST_KNOWLEDGE_IMPORT_COORDINATOR_H
#define VR_TEST_KNOWLEDGE_IMPORT_COORDINATOR_H
#include <stddef.h>
#include <stdbool.h>
#include <stdatomic.h>

/* TEST ONLY. Callback synchronously models create() outcome after the row's
 * transaction is committed; no DB, config or real provider is linked here.
 * Borrowed strings remain valid until callback returns and coordinator
 * consumes result, before next invocation. A missing/invalid id is failure.
 * Abort is distinct from ordinary row error (e.g. unknown commit outcome).
 */
typedef enum { VR_IMPORT_ROW_OK,VR_IMPORT_ROW_ERROR,VR_IMPORT_ROW_ABORT } vr_import_row_state;
typedef struct {
    vr_import_row_state state;
    const char *text;
    size_t length;
} vr_import_row_result;
typedef vr_import_row_result (*vr_import_row_fn)(void *context,const char *prepared,size_t length);
typedef bool (*vr_import_alive_fn)(void *context);
int vr_test_import_coordinate(const char *format,const char *rows,size_t length,
                              const char *lang,size_t lang_length,const char *domain,size_t domain_length,
                              const atomic_bool *cancelled,vr_import_alive_fn alive,void *alive_context,
                              vr_import_row_fn invoke,void *invoke_context,char **receipt,const char **detail);
#endif
