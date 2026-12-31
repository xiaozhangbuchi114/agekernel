#include <jni.h>

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include "age/direct_mailbox.h"
#include "age/ipc.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define SA_CALL_TIMEOUT_MS 2000U
#define SA_PAGE_SIZE 4096U

struct sa_text {
    char *data;
    size_t length;
    size_t capacity;
};

static volatile struct age_direct_mailbox *sa_mailbox;
static uint8_t *sa_buffer;
static size_t sa_capacity;
static uint64_t sa_sequence;

static void sa_throw(JNIEnv *env, const char *format, ...)
{
    char message[256];
    va_list args;
    jclass type;

    va_start(args, format);
    (void)vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    type = (*env)->FindClass(env, "java/io/IOException");
    if (type)
        (*env)->ThrowNew(env, type, message);
}

static int sa_text_reserve(struct sa_text *text, size_t extra)
{
    size_t required = text->length + extra + 1U;
    size_t capacity;
    char *grown;

    if (required <= text->capacity)
        return 0;
    capacity = text->capacity ? text->capacity : 4096U;
    while (capacity < required)
        capacity *= 2U;
    grown = realloc(text->data, capacity);
    if (!grown)
        return -1;
    text->data = grown;
    text->capacity = capacity;
    return 0;
}

static int sa_text_append(struct sa_text *text, const char *format, ...)
{
    va_list args;
    va_list copy;
    int needed;

    va_start(args, format);
    va_copy(copy, args);
    needed = vsnprintf(NULL, 0, format, copy);
    va_end(copy);
    if (needed < 0 || sa_text_reserve(text, (size_t)needed) != 0) {
        va_end(args);
        return -1;
    }
    (void)vsnprintf(text->data + text->length,
                    text->capacity - text->length, format, args);
    va_end(args);
    text->length += (size_t)needed;
    return 0;
}

static int sa_ensure_mailbox(void)
{
    if (!sa_mailbox) {
        void *page = mmap((void *)(uintptr_t)AGE_DIRECT_MAILBOX_VA,
                          SA_PAGE_SIZE, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                          -1, 0);
        if (page == MAP_FAILED)
            return -errno;
        memset(page, 0, SA_PAGE_SIZE);
        sa_mailbox = page;
        sa_mailbox->magic = AGE_DIRECT_MAILBOX_MAGIC;
        sa_mailbox->version = AGE_DIRECT_MAILBOX_VERSION;
        __atomic_store_n(&sa_mailbox->state, AGE_IPC_IDLE, __ATOMIC_RELEASE);
    }
    return 0;
}

JNIEXPORT jint JNICALL
Java_dev_age_controller_SaNative_nativePrepare(JNIEnv *env, jclass clazz)
{
    int status = sa_ensure_mailbox();

    (void)env;
    (void)clazz;
    if (status != 0)
        return status;
    if (prctl(PR_SET_NAME, AGE_DIRECT_TASK_COMM, 0, 0, 0) != 0)
        return -errno;
    return 0;
}

static int sa_ensure_buffer(size_t size)
{
    if (sa_buffer && size <= sa_capacity)
        return 0;
    if (size > AGE_IPC_CONTROL_DATA_SIZE)
        return -ENOSPC;
    if (!sa_buffer) {
        void *arena = mmap(NULL, AGE_IPC_CONTROL_DATA_SIZE,
                           PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (arena == MAP_FAILED)
            return -errno;
        sa_buffer = arena;
        sa_capacity = AGE_IPC_CONTROL_DATA_SIZE;
    }
    return 0;
}

static age_status_t sa_call(uint32_t opcode, const void *request,
                            uint32_t request_size, uint32_t response_capacity,
                            uint32_t *response_size_out)
{
    uint64_t deadline_ms;
    uint64_t started_ms;
    struct timespec now;
    uint32_t actual;
    age_status_t status;
    size_t needed;

    if (request_size > AGE_IPC_CONTROL_DATA_SIZE ||
        response_capacity > AGE_IPC_CONTROL_DATA_SIZE)
        return AGE_EINVAL;
    if (sa_ensure_mailbox() != 0)
        return AGE_ESTATE;
    needed = request_size > response_capacity ? request_size
                                               : response_capacity;
    if (needed && sa_ensure_buffer(needed) != 0)
        return AGE_ENOMEM;
    /* Touch the whole transfer window so its pages are present before AGE
     * translates response_va through the app page tables. */
    if (needed)
        memset(sa_buffer, 0, needed);
    if (request_size)
        memcpy(sa_buffer, request, request_size);
    sa_mailbox->magic = AGE_DIRECT_MAILBOX_MAGIC;
    sa_mailbox->version = AGE_DIRECT_MAILBOX_VERSION;
    sa_mailbox->opcode = opcode;
    sa_mailbox->sequence = ++sa_sequence;
    sa_mailbox->status = AGE_EPENDING;
    sa_mailbox->request_size = request_size;
    sa_mailbox->response_capacity = response_capacity;
    sa_mailbox->response_size = 0U;
    sa_mailbox->request_va = (uint64_t)(uintptr_t)sa_buffer;
    sa_mailbox->response_va = (uint64_t)(uintptr_t)sa_buffer;
    sa_mailbox->client_cookie = sa_sequence;
    __atomic_store_n(&sa_mailbox->state, AGE_IPC_REQUEST, __ATOMIC_RELEASE);
    clock_gettime(CLOCK_MONOTONIC, &now);
    started_ms = (uint64_t)now.tv_sec * 1000U +
                 (uint64_t)now.tv_nsec / 1000000U;
    deadline_ms = started_ms + SA_CALL_TIMEOUT_MS;
    for (;;) {
        uint32_t state = __atomic_load_n(&sa_mailbox->state,
                                         __ATOMIC_ACQUIRE);
        uint64_t current_ms;

        if (state == AGE_IPC_RESPONSE)
            break;
        if (state == AGE_IPC_IDLE) {
            __atomic_store_n(&sa_mailbox->state, AGE_IPC_IDLE,
                             __ATOMIC_RELEASE);
            return AGE_ESTALE;
        }
        clock_gettime(CLOCK_MONOTONIC, &now);
        current_ms = (uint64_t)now.tv_sec * 1000U +
                     (uint64_t)now.tv_nsec / 1000000U;
        if (current_ms >= deadline_ms) {
            __atomic_store_n(&sa_mailbox->state, AGE_IPC_IDLE,
                             __ATOMIC_RELEASE);
            return AGE_ETIMEOUT;
        }
        usleep(1000U);
    }
    status = sa_mailbox->status;
    actual = sa_mailbox->response_size;
    if (actual > response_capacity || actual > AGE_IPC_CONTROL_DATA_SIZE) {
        status = AGE_ECORRUPT;
        actual = 0U;
    }
    __atomic_store_n(&sa_mailbox->state, AGE_IPC_IDLE, __ATOMIC_RELEASE);
    if (response_size_out)
        *response_size_out = actual;
    return status;
}

static jstring sa_status(JNIEnv *env)
{
    struct age_ipc_info info;
    const struct age_fault_report *fault;
    struct sa_text text = {0};
    uint32_t size = 0U;
    age_status_t status;

    status = sa_call(AGE_IPC_GET_INFO, NULL, 0U, sizeof(info), &size);
    if (status != AGE_OK || size < sizeof(info)) {
        sa_throw(env, "SA status failed: %d", status);
        return NULL;
    }
    memcpy(&info, sa_buffer, sizeof(info));
    fault = &info.last_module_fault;
    if (sa_text_append(&text, "abi=%u\n", info.abi_version) != 0 ||
        sa_text_append(&text, "runtime=%u\n", info.runtime_state) != 0 ||
        sa_text_append(&text, "generation=%llu\n",
                       (unsigned long long)info.boot_generation) != 0 ||
        sa_text_append(&text, "mpidr=%#llx\n",
                       (unsigned long long)info.resident_mpidr) != 0 ||
        sa_text_append(&text, "linux_provider=%llu\n",
                       (unsigned long long)info.linux_provider_module) != 0 ||
        sa_text_append(&text, "modules=%u\n", info.loaded_xox_modules) != 0 ||
        sa_text_append(&text, "features=%#llx\n",
                       (unsigned long long)info.feature_flags) != 0 ||
        sa_text_append(&text, "arena_size=%llu\n",
                       (unsigned long long)info.arena_size) != 0 ||
        sa_text_append(&text, "arena_available=%llu\n",
                       (unsigned long long)info.arena_available) != 0 ||
        sa_text_append(&text, "xox_pool_size=%llu\n",
                       (unsigned long long)info.xox_pool_size) != 0 ||
        sa_text_append(&text, "xox_pool_available=%llu\n",
                       (unsigned long long)info.xox_pool_available) != 0 ||
        sa_text_append(&text, "heap_size=%llu\n",
                       (unsigned long long)info.module_heap_size) != 0 ||
        sa_text_append(&text, "heap_available=%llu\n",
                       (unsigned long long)info.module_heap_available) != 0 ||
        sa_text_append(&text, "heap_allocated=%llu\n",
                       (unsigned long long)info.module_heap_allocated) != 0 ||
        sa_text_append(&text, "heap_peak=%llu\n",
                       (unsigned long long)info.module_heap_peak) != 0 ||
        sa_text_append(&text, "heap_limit=%llu\n",
                       (unsigned long long)info.module_memory_limit) != 0 ||
        sa_text_append(&text, "alloc_failures=%llu\n",
                       (unsigned long long)info.allocation_failures) != 0 ||
        sa_text_append(&text, "invalid_free=%llu\n",
                       (unsigned long long)info.invalid_free_events) != 0 ||
        sa_text_append(&text, "corruption=%llu\n",
                       (unsigned long long)info.memory_corruption_events) != 0 ||
        sa_text_append(&text, "lock_timeouts=%llu\n",
                       (unsigned long long)info.lock_timeout_events) != 0 ||
        sa_text_append(&text, "module_exceptions=%llu\n",
                       (unsigned long long)info.module_exception_events) != 0 ||
        sa_text_append(&text, "module_timeouts=%llu\n",
                       (unsigned long long)info.module_timeout_events) != 0 ||
        sa_text_append(&text, "stack_corruption=%llu\n",
                       (unsigned long long)info.module_stack_corruption_events) != 0 ||
        sa_text_append(&text, "timer_deferred=%llu\n",
                       (unsigned long long)info.timer_deferred_events) != 0 ||
        sa_text_append(&text, "fault_reason=%u\n", fault->reason) != 0 ||
        sa_text_append(&text, "fault_module=%llu\n",
                       (unsigned long long)fault->suspected_module) != 0 ||
        sa_text_append(&text, "mode=SA\nring_slots=0\n") != 0) {
        free(text.data);
        sa_throw(env, "SA status output failed");
        return NULL;
    }
    {
        jstring result = (*env)->NewStringUTF(env, text.data);
        free(text.data);
        return result;
    }
}

JNIEXPORT jstring JNICALL
Java_dev_age_controller_SaNative_nativeStatus(JNIEnv *env, jclass clazz)
{
    (void)clazz;
    return sa_status(env);
}

JNIEXPORT jstring JNICALL
Java_dev_age_controller_SaNative_nativeList(JNIEnv *env, jclass clazz)
{
    struct age_ipc_xox_list_request request;
    struct age_ipc_xox_list_response response;
    struct age_xox_module_info entry;
    struct sa_text text = {0};
    uint32_t capacity = 16U;
    uint32_t total = (uint32_t)(sizeof(response) +
                                capacity * sizeof(entry));
    uint32_t size = 0U;
    uint32_t offset;
    uint32_t index;
    age_status_t status;

    (void)clazz;
    memset(&request, 0, sizeof(request));
    request.max_entries = capacity;
    status = sa_call(AGE_IPC_XOX_LIST, &request, sizeof(request), total, &size);
    if (status != AGE_OK || size < sizeof(response)) {
        sa_throw(env, "SA list failed: %d", status);
        return NULL;
    }
    memcpy(&response, sa_buffer, sizeof(response));
    (void)sa_text_append(&text, "modules=%u/%u\n", response.entry_count,
                         response.total_entries);
    offset = (uint32_t)sizeof(response);
    for (index = 0; index < response.entry_count && index < capacity;
         ++index, offset += (uint32_t)sizeof(entry)) {
        if (offset + sizeof(entry) > size)
            break;
        memcpy(&entry, sa_buffer + offset, sizeof(entry));
        (void)sa_text_append(&text, "  id=%llu state=%u name=%s\n",
                             (unsigned long long)entry.module_id,
                             entry.state, entry.name);
    }
    if (!text.data) {
        sa_throw(env, "SA list output failed");
        return NULL;
    }
    {
        jstring result = (*env)->NewStringUTF(env, text.data);
        free(text.data);
        return result;
    }
}

static void sa_append_uuid(struct sa_text *text, const struct age_uuid *uuid)
{
    char hex[33];
    uint32_t index;

    for (index = 0; index < 16U; ++index)
        (void)snprintf(hex + index * 2U, 3U, "%02x", uuid->bytes[index]);
    hex[32] = '\0';
    (void)sa_text_append(text, "%s", hex);
}

JNIEXPORT jstring JNICALL
Java_dev_age_controller_SaNative_nativeServices(JNIEnv *env, jclass clazz)
{
    struct age_ipc_service_list_request request;
    struct age_ipc_service_list_response response;
    struct age_ipc_service_info entry;
    struct sa_text text = {0};
    uint32_t capacity = 8U;
    uint32_t total = (uint32_t)(sizeof(response) +
                                capacity * sizeof(entry));
    uint32_t size = 0U;
    uint32_t offset;
    uint32_t index;
    age_status_t status;

    (void)clazz;
    memset(&request, 0, sizeof(request));
    request.max_entries = capacity;
    status = sa_call(AGE_IPC_SERVICE_LIST, &request, sizeof(request),
                     total, &size);
    if (status != AGE_OK || size < sizeof(response)) {
        sa_throw(env, "SA services failed: %d", status);
        return NULL;
    }
    memcpy(&response, sa_buffer, sizeof(response));
    (void)sa_text_append(&text, "services=%u/%u\n", response.entry_count,
                         response.total_entries);
    offset = (uint32_t)sizeof(response);
    for (index = 0; index < response.entry_count && index < capacity;
         ++index, offset += (uint32_t)sizeof(entry)) {
        if (offset + sizeof(entry) > size)
            break;
        memcpy(&entry, sa_buffer + offset, sizeof(entry));
        (void)sa_text_append(&text, "  api=");
        sa_append_uuid(&text, &entry.uuid);
        (void)sa_text_append(&text,
                             " ver=0x%x provider=%u methods=%u flags=0x%x\n",
                             entry.interface_version, entry.provider_module,
                             entry.method_count, entry.flags);
        (void)sa_text_append(&text, "    name=%s\n", entry.name);
        (void)sa_text_append(&text, "    doc=%s\n", entry.description);
    }
    if (!text.data) {
        sa_throw(env, "SA services output failed");
        return NULL;
    }
    {
        jstring result = (*env)->NewStringUTF(env, text.data);
        free(text.data);
        return result;
    }
}

JNIEXPORT jstring JNICALL
Java_dev_age_controller_SaNative_nativeLoad(JNIEnv *env, jclass clazz,
                                            jbyteArray image)
{
    jbyte *bytes;
    jsize length;
    age_module_id_t module_id = 0U;
    uint32_t size = 0U;
    age_status_t status;
    char output[128];

    (void)clazz;
    if (!image) {
        sa_throw(env, "SA load: missing module image");
        return NULL;
    }
    length = (*env)->GetArrayLength(env, image);
    if (length <= 0 || (uint64_t)length > AGE_IPC_CONTROL_DATA_SIZE) {
        sa_throw(env, "SA load: invalid module size");
        return NULL;
    }
    bytes = (*env)->GetByteArrayElements(env, image, NULL);
    if (!bytes) {
        sa_throw(env, "SA load: cannot read module image");
        return NULL;
    }
    status = sa_call(AGE_IPC_XOX_LOAD, bytes, (uint32_t)length,
                     (uint32_t)sizeof(module_id), &size);
    (*env)->ReleaseByteArrayElements(env, image, bytes, JNI_ABORT);
    if (status == AGE_OK && size >= sizeof(module_id))
        memcpy(&module_id, sa_buffer, sizeof(module_id));
    (void)snprintf(output, sizeof(output), "load status=%d id=%llu\n",
                   status, (unsigned long long)module_id);
    return (*env)->NewStringUTF(env, output);
}

JNIEXPORT jstring JNICALL
Java_dev_age_controller_SaNative_nativeUnload(JNIEnv *env, jclass clazz,
                                              jlong module_id)
{
    age_module_id_t id = (age_module_id_t)module_id;
    age_status_t status;
    char output[64];

    (void)clazz;
    status = sa_call(AGE_IPC_XOX_UNLOAD, &id, sizeof(id), 0U, NULL);
    (void)snprintf(output, sizeof(output), "unload status=%d\n", status);
    return (*env)->NewStringUTF(env, output);
}
