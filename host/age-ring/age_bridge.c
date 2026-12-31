/*
 * age_bridge - one-shot controller bridge for the Arrogance control ring.
 *
 * Runs as root (the controller app launches it through su), maps the IPC
 * window exposed by age_ring_map and performs exactly one request per
 * invocation.  Output is line-oriented so a UI can show it verbatim.
 *
 * usage: age_bridge ping | info | list
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#include "age/direct_mailbox.h"
#include "age/ipc.h"

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

#define AGE_RING_DEVICE "/dev/ageipc"
#define AGE_RING_NODE "/dev/.agx"
#define AGE_RING_MAJOR 233
#define AGE_RING_MINOR 0
#define AGE_RING_MAP_SIZE (12UL * 1024UL * 1024UL)

enum age_bridge_mode {
	AGE_BRIDGE_AUTO = 0,
	AGE_BRIDGE_SA,
	AGE_BRIDGE_LKM,
};

static enum age_bridge_mode requested_mode = AGE_BRIDGE_AUTO;
static int direct_mode;
static struct age_ipc_region *direct_ipc;
static volatile struct age_direct_mailbox *direct_mailbox;
static uint64_t direct_sequence;
static uint32_t direct_timeout_ms = 10000U;

static void close_window(struct age_ipc_region *ipc);

static int set_bridge_mode(const char *value)
{
	if (!value || !*value || !strcasecmp(value, "auto"))
		requested_mode = AGE_BRIDGE_AUTO;
	else if (!strcasecmp(value, "sa") || !strcasecmp(value, "standalone"))
		requested_mode = AGE_BRIDGE_SA;
	else if (!strcasecmp(value, "lkm"))
		requested_mode = AGE_BRIDGE_LKM;
	else
		return -1;
	return 0;
}

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/*
 * Large requests cannot ride the 4 KiB ring slot: module images go through the
 * legacy control mailbox, whose payload buffer is control_data (8 MiB) inside
 * the same mmapped window.
 */
static age_status_t direct_call(uint32_t opcode, const void *request,
				uint32_t request_size, void *response,
				uint32_t response_capacity,
				uint32_t *response_size)
{
	const uint8_t *input = request;
	uint8_t *buffer = direct_ipc ? direct_ipc->control_data : NULL;
	uint64_t deadline;
	uint32_t actual;
	uint32_t i;
	age_status_t status;

	if (!direct_mode || !direct_ipc || !direct_mailbox || !buffer)
		return AGE_ESTATE;
	if (request_size > AGE_IPC_CONTROL_DATA_SIZE ||
	    response_capacity > AGE_IPC_CONTROL_DATA_SIZE)
		return AGE_EINVAL;
	for (i = 0; i < request_size; ++i)
		buffer[i] = input[i];
	direct_mailbox->magic = AGE_DIRECT_MAILBOX_MAGIC;
	direct_mailbox->version = AGE_DIRECT_MAILBOX_VERSION;
	direct_mailbox->opcode = opcode;
	direct_mailbox->sequence = ++direct_sequence;
	direct_mailbox->status = AGE_EPENDING;
	direct_mailbox->request_size = request_size;
	direct_mailbox->response_capacity = response_capacity;
	direct_mailbox->response_size = 0U;
	direct_mailbox->request_va = (uint64_t)(uintptr_t)buffer;
	direct_mailbox->response_va = (uint64_t)(uintptr_t)buffer;
	direct_mailbox->client_cookie = ((uint64_t)getpid() << 32) ^
					direct_sequence;
	__atomic_store_n(&direct_mailbox->state, AGE_IPC_REQUEST,
				__ATOMIC_RELEASE);
	deadline = now_ms() + direct_timeout_ms;
	for (;;) {
		uint32_t state = __atomic_load_n(&direct_mailbox->state,
						__ATOMIC_ACQUIRE);

		if (state == AGE_IPC_RESPONSE)
			break;
		if (state == AGE_IPC_IDLE) {
			printf("SA mailbox cancelled\n");
			return AGE_ESTALE;
		}
		if (now_ms() >= deadline) {
			__atomic_store_n(&direct_mailbox->state, AGE_IPC_IDLE,
					__ATOMIC_RELEASE);
			return AGE_ETIMEOUT;
		}
	}
	status = direct_mailbox->status;
	actual = direct_mailbox->response_size;
	if (actual > response_capacity || actual > AGE_IPC_CONTROL_DATA_SIZE) {
		status = AGE_ECORRUPT;
		actual = 0U;
	} else if (actual && response) {
		for (i = 0; i < actual; ++i)
			((uint8_t *)response)[i] = buffer[i];
	}
	if (response_size)
		*response_size = actual;
	__atomic_store_n(&direct_mailbox->state, AGE_IPC_IDLE,
			__ATOMIC_RELEASE);
	if (opcode == AGE_IPC_GET_INFO && actual >= sizeof(struct age_ipc_info)) {
		const struct age_ipc_info *info =
			(const struct age_ipc_info *)buffer;

		direct_ipc->runtime_state = info->runtime_state;
		direct_ipc->boot_generation = info->boot_generation;
		direct_ipc->resident_mpidr = info->resident_mpidr;
	}
	return status;
}

static age_status_t mailbox_call(struct age_ipc_region *ipc, uint32_t opcode,
				 const void *request, uint32_t request_size,
				 void *response, uint32_t response_capacity,
				 uint32_t *response_size)
{
	struct age_ipc_mailbox *mailbox = (struct age_ipc_mailbox *)&ipc->control;
	uint32_t state;
	uint32_t actual;
	age_status_t status;
	uint64_t deadline;
	uint32_t i;

	if (direct_mode)
		return direct_call(opcode, request, request_size, response,
				   response_capacity, response_size);
	if (request_size > AGE_IPC_CONTROL_DATA_SIZE ||
	    response_capacity > AGE_IPC_CONTROL_DATA_SIZE)
		return AGE_EINVAL;
	state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
	if (state != AGE_IPC_IDLE)
		return AGE_EBUSY;

	for (i = 0; i < request_size; ++i)
		ipc->control_data[i] = ((const uint8_t *)request)[i];
	mailbox->opcode = opcode;
	mailbox->sequence++;
	mailbox->request_size = request_size;
	mailbox->response_capacity = response_capacity;
	mailbox->response_size = 0U;
	mailbox->status = AGE_EPENDING;
	__atomic_store_n(&mailbox->state, AGE_IPC_REQUEST, __ATOMIC_RELEASE);

	deadline = now_ms() + 10000U;
	for (;;) {
		state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
		if (state == AGE_IPC_RESPONSE)
			break;
		if (state == AGE_IPC_IDLE) {
			printf("mailbox cancelled\n");
			return AGE_ESTALE;
		}
		if (now_ms() >= deadline)
			return AGE_ETIMEOUT;
	}
	status = mailbox->status;
	actual = mailbox->response_size;
	if (actual > response_capacity || actual > AGE_IPC_CONTROL_DATA_SIZE) {
		status = AGE_ECORRUPT;
		actual = 0U;
	} else if (actual && response) {
		for (i = 0; i < actual; ++i)
			((uint8_t *)response)[i] = ipc->control_data[i];
	}
	if (response_size)
		*response_size = actual;
	__atomic_store_n(&mailbox->state, AGE_IPC_IDLE, __ATOMIC_RELEASE);
	return status;
}

static age_status_t ring_call(struct age_ipc_ring *ring, uint32_t opcode,
			      const void *request, uint32_t request_size,
			      void *response, uint32_t response_capacity,
			      uint32_t *response_size)
{
	uint32_t count = ring->slot_count;
	uint32_t index;
	uint32_t state;
	uint32_t actual;
	age_status_t status;
	uint64_t deadline;
	struct age_ipc_ring_slot *slot;
	uint32_t i;

	if (direct_mode)
		return direct_call(opcode, request, request_size, response,
				   response_capacity, response_size);
	if (!count)
		return AGE_ESTATE;
	if (request_size > AGE_IPC_RING_SLOT_DATA_SIZE ||
	    response_capacity > AGE_IPC_RING_SLOT_DATA_SIZE)
		return AGE_EINVAL;

	index = __atomic_load_n(&ring->consumer, __ATOMIC_ACQUIRE);
	slot = &ring->slots[index % count];
	if (__atomic_load_n(&slot->state, __ATOMIC_ACQUIRE) != AGE_IPC_RING_FREE)
		return AGE_EBUSY;

	for (i = 0; i < request_size; ++i)
		slot->payload[i] = ((const uint8_t *)request)[i];
	slot->opcode = opcode;
	slot->sequence = index + 1U;
	slot->request_size = request_size;
	slot->response_size = 0U;
	slot->status = AGE_EPENDING;
	__atomic_store_n(&slot->state, AGE_IPC_RING_REQUEST, __ATOMIC_RELEASE);
	__atomic_store_n(&ring->producer, index + 1U, __ATOMIC_RELEASE);

	deadline = now_ms() + 2000U;
	for (;;) {
		state = __atomic_load_n(&slot->state, __ATOMIC_ACQUIRE);
		if (state == AGE_IPC_RING_RESPONSE)
			break;
		if (now_ms() >= deadline)
			return AGE_ETIMEOUT;
	}
	status = slot->status;
	actual = slot->response_size;
	if (actual > response_capacity || actual > AGE_IPC_RING_SLOT_DATA_SIZE) {
		status = AGE_ECORRUPT;
		actual = 0U;
	} else if (actual && response) {
		for (i = 0; i < actual; ++i)
			((uint8_t *)response)[i] = slot->payload[i];
	}
	if (response_size)
		*response_size = actual;
	__atomic_store_n(&slot->state, AGE_IPC_RING_FREE, __ATOMIC_RELEASE);
	return status;
}

/*
 * The node is not persistent on disk: create one at a hidden path with mknod
 * and unlink it immediately after open. It stays valid while open (misc
 * devices resolve by major 10 + fixed minor), but it is invisible in /dev and
 * the directory.
 */
static int open_node(void)
{
	unlink(AGE_RING_NODE);
	if (mknod(AGE_RING_NODE, S_IFCHR | 0600,
		  makedev(AGE_RING_MAJOR, AGE_RING_MINOR)) == 0) {
		int fd = open(AGE_RING_NODE, O_RDWR);

		unlink(AGE_RING_NODE);
		if (fd >= 0)
			return fd;
	}
	return open(AGE_RING_DEVICE, O_RDWR);
}

static struct age_ipc_region *direct_open_window(void)
{
	void *page;
	struct age_ipc_region *ipc;

	page = mmap((void *)(uintptr_t)AGE_DIRECT_MAILBOX_VA, 4096U,
		    PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (page == MAP_FAILED) {
		printf("error SA mailbox mmap: %s\n", strerror(errno));
		return NULL;
	}
	ipc = mmap(NULL, AGE_RING_MAP_SIZE, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (ipc == MAP_FAILED) {
		printf("error SA arena mmap: %s\n", strerror(errno));
		munmap(page, 4096U);
		return NULL;
	}
	if (prctl(PR_SET_NAME, AGE_DIRECT_TASK_COMM, 0, 0, 0) != 0) {
		printf("error SA task name: %s\n", strerror(errno));
		munmap(ipc, AGE_RING_MAP_SIZE);
		munmap(page, 4096U);
		return NULL;
	}
	memset(page, 0, 4096U);
	memset(ipc, 0, sizeof(*ipc));
	direct_mailbox = page;
	direct_mailbox->magic = AGE_DIRECT_MAILBOX_MAGIC;
	direct_mailbox->version = AGE_DIRECT_MAILBOX_VERSION;
	__atomic_store_n(&direct_mailbox->state, AGE_IPC_IDLE, __ATOMIC_RELEASE);
	direct_ipc = ipc;
	direct_mode = 1;
	return ipc;
}

static int sa_probe(void)
{
	uint32_t response_size = 0U;
	uint32_t saved_timeout = direct_timeout_ms;
	age_status_t status;

	direct_timeout_ms = 1500U;
	status = direct_call(AGE_IPC_PING, NULL, 0U, NULL, 0U,
			     &response_size);
	direct_timeout_ms = saved_timeout;
	return status == AGE_OK;
}

static struct age_ipc_region *open_window(void)
{
	struct age_ipc_region *ipc;
	void *map;
	int fd;

	if (requested_mode == AGE_BRIDGE_SA)
		return direct_open_window();
	if (requested_mode == AGE_BRIDGE_AUTO) {
		struct age_ipc_region *direct = direct_open_window();

		if (direct) {
			if (sa_probe())
				return direct;
			close_window(direct);
		}
	}
	fd = open_node();
	if (fd < 0) {
		printf("error open %s: %s\n", AGE_RING_NODE, strerror(errno));
		return NULL;
	}
	map = mmap(NULL, AGE_RING_MAP_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, 0);
	close(fd);
	if (map == MAP_FAILED) {
		printf("error mmap: %s\n", strerror(errno));
		return NULL;
	}
	ipc = map;
	if (ipc->magic != AGE_IPC_MAGIC) {
		printf("error ipc magic=%#x (expected %#x)\n", ipc->magic,
		       AGE_IPC_MAGIC);
		munmap(map, AGE_RING_MAP_SIZE);
		return NULL;
	}
	return ipc;
}

static void close_window(struct age_ipc_region *ipc)
{
	if (!ipc)
		return;
	if (direct_mode) {
		direct_mode = 0;
		direct_ipc = NULL;
		direct_mailbox = NULL;
	}
	munmap(ipc, AGE_RING_MAP_SIZE);
}

static const char *runtime_name(uint32_t state)
{
	switch (state) {
	case AGE_IPC_RUNTIME_BOOTING:
		return "booting";
	case AGE_IPC_RUNTIME_READY:
		return "ready";
	case AGE_IPC_RUNTIME_PANIC:
		return "panic";
	default:
		return "reset";
	}
}

static void print_uuid(const struct age_uuid *uuid)
{
	uint32_t index;

	for (index = 0; index < 16U; ++index)
		printf("%02x", uuid->bytes[index]);
}

static void print_status(const struct age_ipc_info *info,
			 const struct age_ipc_region *ipc)
{
	const struct age_fault_report *fault = &info->last_module_fault;

	printf("abi=%u\n", info->abi_version);
	printf("runtime=%u\n", info->runtime_state);
	printf("generation=%llu\n", (unsigned long long)info->boot_generation);
	printf("mpidr=%#llx\n", (unsigned long long)info->resident_mpidr);
	printf("linux_provider=%llu\n",
	       (unsigned long long)info->linux_provider_module);
	printf("modules=%u\n", info->loaded_xox_modules);
	printf("features=%#llx\n", (unsigned long long)info->feature_flags);
	printf("arena_size=%llu\n", (unsigned long long)info->arena_size);
	printf("arena_available=%llu\n",
	       (unsigned long long)info->arena_available);
	printf("xox_pool_size=%llu\n",
	       (unsigned long long)info->xox_pool_size);
	printf("xox_pool_available=%llu\n",
	       (unsigned long long)info->xox_pool_available);
	printf("heap_size=%llu\n", (unsigned long long)info->module_heap_size);
	printf("heap_available=%llu\n",
	       (unsigned long long)info->module_heap_available);
	printf("heap_allocated=%llu\n",
	       (unsigned long long)info->module_heap_allocated);
	printf("heap_peak=%llu\n", (unsigned long long)info->module_heap_peak);
	printf("heap_limit=%llu\n",
	       (unsigned long long)info->module_memory_limit);
	printf("alloc_failures=%llu\n",
	       (unsigned long long)info->allocation_failures);
	printf("invalid_free=%llu\n",
	       (unsigned long long)info->invalid_free_events);
	printf("corruption=%llu\n",
	       (unsigned long long)info->memory_corruption_events);
	printf("lock_timeouts=%llu\n",
	       (unsigned long long)info->lock_timeout_events);
	printf("module_exceptions=%llu\n",
	       (unsigned long long)info->module_exception_events);
	printf("module_timeouts=%llu\n",
	       (unsigned long long)info->module_timeout_events);
	printf("stack_corruption=%llu\n",
	       (unsigned long long)info->module_stack_corruption_events);
	printf("timer_deferred=%llu\n",
	       (unsigned long long)info->timer_deferred_events);
	printf("fault_reason=%u\n", fault->reason);
	printf("fault_module=%llu\n",
	       (unsigned long long)fault->suspected_module);
	printf("mode=%s\n", direct_mode ? "SA" : "LKM");
	printf("ring_slots=%u\n", ipc->control_ring.slot_count);
}

static void hexdump(const uint8_t *data, uint32_t size)
{
	uint32_t line;

	for (line = 0; line < size; line += 16U) {
		uint32_t index;

		printf("  %04x:", line);
		for (index = 0; index < 16U && line + index < size; ++index)
			printf(" %02x", data[line + index]);
		printf("\n");
	}
}

/* Find the first mapping in /proc/<pid>/maps whose name contains filter. */
static int find_mapping(unsigned pid, const char *filter, uint64_t *base,
			uint64_t *size)
{
	char path[64];
	char line[512];
	FILE *maps;
	int found = 0;

	snprintf(path, sizeof(path), "/proc/%u/maps", pid);
	maps = fopen(path, "r");
	if (!maps)
		return -1;
	while (fgets(line, sizeof(line), maps)) {
		unsigned long long start;
		unsigned long long end;

		if (sscanf(line, "%llx-%llx", &start, &end) != 2)
			continue;
		if (filter && !strstr(line, filter))
			continue;
		*base = start;
		*size = end - start;
		found = 1;
		break;
	}
	fclose(maps);
	return found ? 0 : -1;
}

/*
 * Translate a target process VA to a physical address via pagemap. PFNs are
 * visible only to root; unprivileged processes read zeroed bits.
 */
/* Batch pagemap cache: fetch 512 entries (2 MiB) per pread to avoid one syscall per page. */
#define PAGEMAP_CACHE_ENTRIES 512U

static int pagemap_lookup(unsigned pid, uint64_t va, uint64_t *entry_out)
{
	static unsigned cached_pid;
	static uint64_t cached_offset;
	static uint64_t cached[PAGEMAP_CACHE_ENTRIES];
	static int cached_valid;

	uint64_t group = ((va >> 12) / PAGEMAP_CACHE_ENTRIES) *
		PAGEMAP_CACHE_ENTRIES;
	char path[64];
	off_t offset;
	int fd;
	ssize_t got;

	if (cached_valid && cached_pid == pid && cached_offset == group) {
		*entry_out = cached[(va >> 12) % PAGEMAP_CACHE_ENTRIES];
		return 0;
	}
	snprintf(path, sizeof(path), "/proc/%u/pagemap", pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	offset = (off_t)(group * 8U);
	got = pread(fd, cached, sizeof(cached), offset);
	close(fd);
	if (got <= 0) {
		cached_valid = 0;
		return -1;
	}
	cached_pid = pid;
	cached_offset = group;
	cached_valid = 1;
	*entry_out = cached[(va >> 12) % PAGEMAP_CACHE_ENTRIES];
	return 0;
}

static int va_to_pa(unsigned pid, uint64_t va, uint64_t *pa)
{
	uint64_t entry = 0;
	uint64_t pfn;

	if (pagemap_lookup(pid, va, &entry) != 0) {
		printf("pagemap va=%#llx unreadable\n", (unsigned long long)va);
		return -1;
	}
	if (!(entry & (1ULL << 63))) { /* page not present */
		printf("pagemap va=%#llx raw=%#llx not-present\n",
		       (unsigned long long)va, (unsigned long long)entry);
		return -1;
	}
	if (entry & (1ULL << 62)) { /* swapped out */
		printf("pagemap va=%#llx raw=%#llx swapped\n",
		       (unsigned long long)va, (unsigned long long)entry);
		return -1;
	}
	pfn = entry & ((1ULL << 55) - 1U);
	*pa = (pfn << 12) | (va & 0xfffU);
	return 0;
}

static age_status_t phys_write(struct age_ipc_region *ipc, uint64_t pa,
			       const void *buffer, uint32_t size)
{
	uint8_t request[sizeof(struct age_ipc_phys_request) + AGE_IPC_PHYS_MAX];
	struct age_ipc_phys_request header;

	if (size > AGE_IPC_PHYS_MAX)
		return AGE_EINVAL;
	memset(&header, 0, sizeof(header));
	header.physical = pa;
	header.size = size;
	memcpy(request, &header, sizeof(header));
	memcpy(request + sizeof(header), buffer, size);
	return mailbox_call(ipc, AGE_IPC_PHYS_WRITE, request,
			    (uint32_t)sizeof(header) + size, NULL, 0U, NULL);
}

static age_status_t phys_read(struct age_ipc_region *ipc, uint64_t pa,
			      void *buffer, uint32_t size)
{
	struct age_ipc_phys_request request;
	uint32_t actual = size;

	memset(&request, 0, sizeof(request));
	request.physical = pa;
	request.size = size;
	return mailbox_call(ipc, AGE_IPC_PHYS_READ, &request, sizeof(request),
			    buffer, size, &actual);
}

/* Read a target process VA in page chunks; returns bytes actually read. */
static int read_va(struct age_ipc_region *ipc, unsigned pid, uint64_t va,
		   uint8_t *out, uint32_t size)
{
	uint32_t done = 0;

	while (done < size) {
		uint64_t current = va + done;
		uint32_t chunk = 4096U - (uint32_t)(current & 0xfffU);
		uint64_t pa;
		age_status_t status;

		if (chunk > size - done)
			chunk = size - done;
		if (va_to_pa(pid, current, &pa) != 0) {
			printf("unmapped va=%#llx\n",
			       (unsigned long long)current);
			return done ? (int)done : -1;
		}
		status = phys_read(ipc, pa, out + done, chunk);
		if (status != AGE_OK) {
			printf("phys read status=%d pa=%#llx\n", status,
			       (unsigned long long)pa);
			return done ? (int)done : -1;
		}
		done += chunk;
	}
	return (int)done;
}

static int parse_hex_bytes(const char *hex, uint8_t *out, uint32_t max_bytes,
			   uint32_t *out_len)
{
	size_t slen = strlen(hex);
	uint32_t count = 0;
	size_t i = 0;

	while (i < slen) {
		char c1 = hex[i];
		int hi, lo;

		if (c1 == ':' || c1 == '-' || c1 == ' ') {
			++i;
			continue;
		}
		if (i + 1 >= slen || count >= max_bytes)
			return -1;
		char c2 = hex[i + 1];
		hi = (c1 >= '0' && c1 <= '9') ? (c1 - '0') :
		     (c1 >= 'a' && c1 <= 'f') ? (c1 - 'a' + 10) :
		     (c1 >= 'A' && c1 <= 'F') ? (c1 - 'A' + 10) : -1;
		lo = (c2 >= '0' && c2 <= '9') ? (c2 - '0') :
		     (c2 >= 'a' && c2 <= 'f') ? (c2 - 'a' + 10) :
		     (c2 >= 'A' && c2 <= 'F') ? (c2 - 'A' + 10) : -1;
		if (hi < 0 || lo < 0)
			return -1;
		out[count++] = (uint8_t)((hi << 4) | lo);
		i += 2;
	}
	*out_len = count;
	return 0;
}

static int resolve_service(struct age_ipc_region *ipc, const char *spec,
			   struct age_uuid *uuid_out, uint32_t *ver_out)
{
	uint32_t parsed = 0;
	struct age_ipc_service_list_request req;
	struct age_ipc_service_list_response resp;
	struct age_ipc_service_info entry;
	uint32_t cap = 32U;
	uint32_t total = sizeof(resp) + cap * sizeof(entry);
	uint32_t resp_size = total;
	uint32_t offset;
	age_status_t st;

	if (parse_hex_bytes(spec, uuid_out->bytes, 16U, &parsed) == 0 &&
	    parsed == 16U) {
		*ver_out = 0x00010000U;
		return 0;
	}
	memset(&req, 0, sizeof(req));
	req.max_entries = cap;
	st = mailbox_call(ipc, AGE_IPC_SERVICE_LIST, &req, sizeof(req),
			  NULL, total, &resp_size);
	if (st != AGE_OK || resp_size < sizeof(resp))
		return -1;
	memcpy(&resp, ipc->control_data, sizeof(resp));
	offset = (uint32_t)sizeof(resp);
	for (uint32_t i = 0; i < resp.entry_count && i < cap;
	     ++i, offset += (uint32_t)sizeof(entry)) {
		if (offset + sizeof(entry) > resp_size)
			break;
		memcpy(&entry, ipc->control_data + offset, sizeof(entry));
		if (!strcmp(entry.name, spec)) {
			*uuid_out = entry.uuid;
			*ver_out = entry.interface_version;
			return 0;
		}
	}
	return -1;
}

int main(int argc, char **argv)
{
	struct age_ipc_region *ipc;
	struct age_ipc_info info;
	uint32_t response_size = 0U;
	age_status_t status;
	const char *command;

	if (argc < 2) {
		fprintf(stderr, "usage: %s [--mode auto|sa|lkm] ping|info|status|list|services|load <file>|unload <id>"
			"|maps <pid> [filter]|base <pid> <name>"
			"|peek <pid> <va> <len>|chain <pid> <va> <len> [off...]\n",
			argv[0]);
		return 2;
	}
	{
		const char *environment_mode = getenv("AGE_MODE");

		if (environment_mode && set_bridge_mode(environment_mode) != 0) {
			fprintf(stderr, "invalid AGE_MODE: %s\n", environment_mode);
			return 2;
		}
		while (argc >= 2) {
			if (!strncmp(argv[1], "--mode=", 7)) {
				if (set_bridge_mode(argv[1] + 7) != 0) {
					fprintf(stderr, "invalid --mode: %s\n", argv[1] + 7);
					return 2;
				}
				argv++;
				argc--;
			} else if (!strcmp(argv[1], "--mode") && argc >= 3) {
				if (set_bridge_mode(argv[2]) != 0) {
					fprintf(stderr, "invalid --mode: %s\n", argv[2]);
					return 2;
				}
				argv += 2;
				argc -= 2;
			} else {
				break;
			}
		}
	}
	if (argc < 2) {
		fprintf(stderr, "missing command\n");
		return 2;
	}
	command = argv[1];
	ipc = open_window();
	if (!ipc)
		return 1;

	if (!strcmp(command, "ping")) {
		status = ring_call(&ipc->control_ring, AGE_IPC_PING, NULL, 0U,
				   NULL, 0U, &response_size);
		printf("ping status=%d\n", status);
		close_window(ipc);
		return status == AGE_OK ? 0 : 1;
	}

	if (!strcmp(command, "info")) {
		memset(&info, 0, sizeof(info));
		response_size = sizeof(info);
		status = ring_call(&ipc->control_ring, AGE_IPC_GET_INFO, NULL,
				   0U, &info, sizeof(info), &response_size);
		if (status != AGE_OK || response_size != sizeof(info)) {
			printf("info status=%d response_size=%u\n", status,
			       response_size);
			close_window(ipc);
			return 1;
		}
		printf("state=%s generation=%llu mpidr=%#llx\n",
		       runtime_name(ipc->runtime_state),
		       (unsigned long long)ipc->boot_generation,
		       (unsigned long long)ipc->resident_mpidr);
		printf("abi=%#x modules=%u\n", info.abi_version,
		       info.loaded_xox_modules);
		printf("arena=%llu/%llu\n", (unsigned long long)info.arena_available,
		       (unsigned long long)info.arena_size);
		printf("xox_pool=%llu/%llu\n",
		       (unsigned long long)info.xox_pool_available,
		       (unsigned long long)info.xox_pool_size);
		printf("module_heap=%llu/%llu limit=%llu\n",
		       (unsigned long long)info.module_heap_available,
		       (unsigned long long)info.module_heap_size,
		       (unsigned long long)info.module_memory_limit);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "status")) {
		struct age_ipc_info status_info;

		response_size = sizeof(status_info);
		status = ring_call(&ipc->control_ring, AGE_IPC_GET_INFO, NULL, 0U,
				   &status_info, sizeof(status_info), &response_size);
		if (status != AGE_OK || response_size != sizeof(status_info)) {
			printf("error=%d\n", status);
			close_window(ipc);
			return 1;
		}
		print_status(&status_info, ipc);
		close_window(ipc);
		return 0;
	}
	if (!strcmp(command, "services")) {
		struct age_ipc_service_list_request request;
		struct age_ipc_service_list_response response;
		struct age_ipc_service_info entry;
		uint32_t capacity = 8U;
		uint32_t total = sizeof(response) + capacity * sizeof(entry);
		uint32_t offset;

		memset(&request, 0, sizeof(request));
		request.max_entries = capacity;
		response_size = total;
		status = mailbox_call(ipc, AGE_IPC_SERVICE_LIST, &request,
				      sizeof(request), NULL, total, &response_size);
		if (status != AGE_OK) {
			printf("services status=%d\n", status);
			close_window(ipc);
			return 1;
		}
		memcpy(&response, ipc->control_data, sizeof(response));
		printf("services=%u/%u\n", response.entry_count,
		       response.total_entries);
		offset = (uint32_t)sizeof(response);
		for (uint32_t i = 0; i < response.entry_count && i < capacity;
		     ++i, offset += (uint32_t)sizeof(entry)) {
			if (offset + sizeof(entry) > response_size)
				break;
			memcpy(&entry, ipc->control_data + offset, sizeof(entry));
			printf("  api=");
			print_uuid(&entry.uuid);
			printf(" ver=0x%x provider=%u methods=%u flags=0x%x\n",
			       entry.interface_version, entry.provider_module,
			       entry.method_count, entry.flags);
			printf("    name=%s\n", entry.name);
			printf("    doc=%s\n", entry.description);
		}
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "list")) {
		struct age_ipc_xox_list_request request;
		struct age_ipc_xox_list_response response;
		struct age_xox_module_info entry;
		uint32_t capacity = 16U;
		uint32_t total = sizeof(response) + capacity * sizeof(entry);
		uint32_t offset;

		memset(&request, 0, sizeof(request));
		request.max_entries = capacity;
		/* The resident needs a real response buffer: it writes the header at
		 * control_data offset 0 and the entry array right behind it. */
		response_size = total;
		status = mailbox_call(ipc, AGE_IPC_XOX_LIST, &request,
				      sizeof(request),
				      NULL, total, &response_size);
		if (status != AGE_OK) {
			printf("list status=%d\n", status);
			close_window(ipc);
			return 1;
		}
		/* The resident writes the header first, then the entry array in
		 * control_data in place; read it straight from the mapping. */
		memcpy(&response, ipc->control_data, sizeof(response));
		printf("modules=%u/%u\n", response.entry_count,
		       response.total_entries);
		offset = (uint32_t)sizeof(response);
		for (uint32_t i = 0; i < response.entry_count && i < capacity;
		     ++i, offset += (uint32_t)sizeof(entry)) {
			if (offset + sizeof(entry) > total ||
			    offset + sizeof(entry) > response_size)
				break;
			memcpy(&entry, ipc->control_data + offset, sizeof(entry));
			printf("  id=%llu state=%u name=%s\n",
			       (unsigned long long)entry.module_id, entry.state,
			       entry.name);
		}
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "base")) {
		unsigned pid;
		uint64_t base = 0;
		uint64_t size = 0;

		if (argc != 4 || !(pid = (unsigned)strtoul(argv[2], NULL, 0))) {
			fprintf(stderr, "usage: %s base <pid> <name>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		if (find_mapping(pid, argv[3], &base, &size) != 0) {
			printf("error: no mapping matching %s\n", argv[3]);
			close_window(ipc);
			return 1;
		}
		printf("base=%#llx size=%#llx\n", (unsigned long long)base,
		       (unsigned long long)size);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "peek")) {
		unsigned pid;
		uint64_t va;
		uint32_t length;
		uint8_t *buffer;
		int got;

		if (argc != 5 || !(pid = (unsigned)strtoul(argv[2], NULL, 0))) {
			fprintf(stderr, "usage: %s peek <pid> <va> <len>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		va = strtoull(argv[3], NULL, 0);
		length = (uint32_t)strtoul(argv[4], NULL, 0);
		if (!length || length > AGE_IPC_PHYS_MAX) {
			fprintf(stderr, "length must be 1..%u\n", AGE_IPC_PHYS_MAX);
			close_window(ipc);
			return 2;
		}
		buffer = malloc(length);
		if (!buffer) {
			close_window(ipc);
			return 1;
		}
		got = read_va(ipc, pid, va, buffer, length);
		if (got > 0) {
			printf("peek pid=%u va=%#llx read=%d\n", pid,
			       (unsigned long long)va, got);
			hexdump(buffer, (uint32_t)got);
		}
		free(buffer);
		close_window(ipc);
		return got > 0 ? 0 : 1;
	}

	if (!strcmp(command, "chain")) {
		unsigned pid;
		uint64_t current;
		uint32_t length;
		uint8_t *buffer;
		int got;
		int index;

		if (argc < 5) {
			fprintf(stderr,
				"usage: %s chain <pid> <va> <len> [offset...]\n",
				argv[0]);
			close_window(ipc);
			return 2;
		}
		pid = (unsigned)strtoul(argv[2], NULL, 0);
		current = strtoull(argv[3], NULL, 0);
		length = (uint32_t)strtoul(argv[4], NULL, 0);
		if (!pid || !length || length > AGE_IPC_PHYS_MAX) {
			close_window(ipc);
			return 2;
		}
		for (index = 5; index < argc; ++index) {
			uint64_t pointer = 0;
			int64_t offset = strtoll(argv[index], NULL, 0);

			if (read_va(ipc, pid, current, (uint8_t *)&pointer,
				    sizeof(pointer)) != (int)sizeof(pointer) ||
			    !pointer) {
				printf("chain broke at %#llx\n",
				       (unsigned long long)current);
				close_window(ipc);
				return 1;
			}
			current = pointer + (uint64_t)offset;
			printf("chain[%d] %#llx -> %#llx (off %lld)\n", index - 5,
			       (unsigned long long)pointer,
			       (unsigned long long)current, (long long)offset);
		}
		buffer = malloc(length);
		if (!buffer) {
			close_window(ipc);
			return 1;
		}
		got = read_va(ipc, pid, current, buffer, length);
		if (got > 0) {
			printf("chain end pid=%u va=%#llx read=%d\n", pid,
			       (unsigned long long)current, got);
			hexdump(buffer, (uint32_t)got);
		}
		free(buffer);
		close_window(ipc);
		return got > 0 ? 0 : 1;
	}

	if (!strcmp(command, "bench")) {
		unsigned pid;
		uint64_t va;
		uint32_t length;
		uint32_t iterations;
		uint8_t *buffer;
		struct timespec start;
		struct timespec end;
		uint64_t elapsed_ns;
		uint32_t index;

		if (argc != 6 || !(pid = (unsigned)strtoul(argv[2], NULL, 0))) {
			fprintf(stderr,
				"usage: %s bench <pid> <va> <len> <iters>\n",
				argv[0]);
			close_window(ipc);
			return 2;
		}
		va = strtoull(argv[3], NULL, 0);
		length = (uint32_t)strtoul(argv[4], NULL, 0);
		iterations = (uint32_t)strtoul(argv[5], NULL, 0);
		if (!length || length > AGE_IPC_PHYS_MAX || !iterations) {
			close_window(ipc);
			return 2;
		}
		buffer = malloc(length);
		if (!buffer) {
			close_window(ipc);
			return 1;
		}
		clock_gettime(CLOCK_MONOTONIC, &start);
		for (index = 0; index < iterations; ++index) {
			if (read_va(ipc, pid, va, buffer, length) != (int)length) {
				printf("bench aborted at iteration %u\n", index);
				break;
			}
		}
		clock_gettime(CLOCK_MONOTONIC, &end);
		elapsed_ns = (uint64_t)(end.tv_sec - start.tv_sec) * 1000000000ULL +
			(uint64_t)(end.tv_nsec - start.tv_nsec);
		if (index) {
			uint64_t per_iter_ns = elapsed_ns / index;
			uint64_t pages = (length + 4095U) / 4096U;
			uint64_t kib_per_s = (uint64_t)length * index * 1000000000ULL /
				(elapsed_ns ? elapsed_ns : 1U) / 1024U;

			printf("bench len=%u iters=%u total_ms=%llu per_iter_us=%llu "
			       "per_page_us=%llu KiBps=%llu\n",
			       length, index,
			       (unsigned long long)(elapsed_ns / 1000000ULL),
			       (unsigned long long)(per_iter_ns / 1000ULL),
			       (unsigned long long)(per_iter_ns / pages / 1000ULL),
			       (unsigned long long)kib_per_s);
		}
		free(buffer);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "paof")) {
		unsigned pid;
		uint64_t va;
		uint64_t pa;

		if (argc != 4 || !(pid = (unsigned)strtoul(argv[2], NULL, 0))) {
			fprintf(stderr, "usage: %s paof <pid> <va>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		va = strtoull(argv[3], NULL, 0);
		if (va_to_pa(pid, va, &pa) != 0) {
			printf("paof failed\n");
			close_window(ipc);
			return 1;
		}
		printf("%#llx\n", (unsigned long long)pa);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "physpeek")) {
		uint64_t pa;
		uint32_t length;
		uint8_t *buffer;
		age_status_t status;

		if (argc != 4) {
			fprintf(stderr, "usage: %s physpeek <pa> <len>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		pa = strtoull(argv[2], NULL, 0);
		length = (uint32_t)strtoul(argv[3], NULL, 0);
		if (!length || length > AGE_IPC_PHYS_MAX) {
			close_window(ipc);
			return 2;
		}
		buffer = malloc(length);
		if (!buffer) {
			close_window(ipc);
			return 1;
		}
		status = phys_read(ipc, pa, buffer, length);
		if (status != AGE_OK) {
			printf("physpeek status=%d\n", status);
			free(buffer);
			close_window(ipc);
			return 1;
		}
		printf("physpeek pa=%#llx len=%u\n", (unsigned long long)pa, length);
		hexdump(buffer, length < 64U ? length : 64U);
		free(buffer);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "physbench")) {
		uint64_t pa;
		uint32_t length;
		uint32_t iterations;
		uint8_t *buffer;
		struct timespec start;
		struct timespec end;
		uint64_t elapsed_ns;
		uint32_t index;

		if (argc != 5) {
			fprintf(stderr, "usage: %s physbench <pa> <len> <iters>\n",
				argv[0]);
			close_window(ipc);
			return 2;
		}
		pa = strtoull(argv[2], NULL, 0);
		length = (uint32_t)strtoul(argv[3], NULL, 0);
		iterations = (uint32_t)strtoul(argv[4], NULL, 0);
		if (!length || length > AGE_IPC_PHYS_MAX || !iterations) {
			close_window(ipc);
			return 2;
		}
		buffer = malloc(length);
		if (!buffer) {
			close_window(ipc);
			return 1;
		}
		clock_gettime(CLOCK_MONOTONIC, &start);
		for (index = 0; index < iterations; ++index) {
			if (phys_read(ipc, pa, buffer, length) != AGE_OK)
				break;
		}
		clock_gettime(CLOCK_MONOTONIC, &end);
		elapsed_ns = (uint64_t)(end.tv_sec - start.tv_sec) * 1000000000ULL +
			(uint64_t)(end.tv_nsec - start.tv_nsec);
		if (index) {
			uint64_t per_iter_ns = elapsed_ns / index;
			uint64_t kib_per_s = (uint64_t)length * index * 1000000000ULL /
				(elapsed_ns ? elapsed_ns : 1U) / 1024U;

			printf("physbench len=%u iters=%u per_iter_us=%llu KiBps=%llu\n",
			       length, index,
			       (unsigned long long)(per_iter_ns / 1000ULL),
			       (unsigned long long)kib_per_s);
		}
		free(buffer);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "wtest")) {
		uint8_t *page;
		uint8_t pattern[16];
		uint8_t snapshot[16];
		uint64_t pa = 0;
		uint64_t entry_before = 0;
		uint64_t entry_after = 0;
		age_status_t status;
		uint32_t index;
		int ok = 1;

		page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
			   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (page == MAP_FAILED) {
			printf("wtest: mmap failed\n");
			close_window(ipc);
			return 1;
		}
		memset(page, 0xAA, 4096);
		for (index = 0; index < sizeof(pattern); ++index)
			pattern[index] = (uint8_t)(0x10U + index);
		memcpy(snapshot, page, sizeof(snapshot));

		if (pagemap_lookup((unsigned)getpid(), (uint64_t)(uintptr_t)page,
				   &entry_before) != 0 ||
		    va_to_pa((unsigned)getpid(), (uint64_t)(uintptr_t)page, &pa) != 0) {
			printf("wtest: cannot resolve own page\n");
			munmap(page, 4096);
			close_window(ipc);
			return 1;
		}

		status = phys_write(ipc, pa, pattern, sizeof(pattern));
		if (status != AGE_OK) {
			printf("wtest: phys_write status=%d\n", status);
			munmap(page, 4096);
			close_window(ipc);
			return 1;
		}

		if (memcmp(page, pattern, sizeof(pattern)) != 0)
			ok = 0;
		if (pagemap_lookup((unsigned)getpid(), (uint64_t)(uintptr_t)page,
				   &entry_after) != 0)
			ok = 0;

		printf("wtest pa=%#llx before=", (unsigned long long)pa);
		for (index = 0; index < 4; ++index)
			printf(" %02x", snapshot[index]);
		printf(" after=");
		for (index = 0; index < 4; ++index)
			printf(" %02x", page[index]);
		printf("\n");
		printf("wtest pagemap_before=%#llx pagemap_after=%#llx same=%s\n",
		       (unsigned long long)entry_before,
		       (unsigned long long)entry_after,
		       entry_before == entry_after ? "yes" : "no");
		printf("wtest result=%s\n", ok ? "PASS" : "FAIL");

		munmap(page, 4096);
		close_window(ipc);
		return ok ? 0 : 1;
	}

	if (!strcmp(command, "ftest")) {
		const char *path;
		uint8_t *mapping;
		uint8_t pattern[8] = {0xde, 0xad, 0xbe, 0xef, 0x41, 0x47, 0x45, 0x21};
		uint8_t before[8];
		uint8_t via_pread[8];
		uint64_t pa = 0;
		age_status_t status;
		int fd;
		int index;

		if (argc != 3) {
			fprintf(stderr, "usage: %s ftest <path>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		path = argv[2];
		fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			printf("ftest: cannot open %s\n", path);
			close_window(ipc);
			return 1;
		}
		mapping = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
		if (mapping == MAP_FAILED) {
			printf("ftest: mmap failed\n");
			close(fd);
			close_window(ipc);
			return 1;
		}
		memcpy(before, mapping, sizeof(before));
		if (va_to_pa((unsigned)getpid(), (uint64_t)(uintptr_t)mapping, &pa) != 0) {
			printf("ftest: cannot resolve page\n");
			munmap(mapping, 4096);
			close(fd);
			close_window(ipc);
			return 1;
		}
		status = phys_write(ipc, pa, pattern, sizeof(pattern));
		if (status != AGE_OK) {
			printf("ftest: phys_write status=%d\n", status);
			munmap(mapping, 4096);
			close(fd);
			close_window(ipc);
			return 1;
		}
		/* Alternative way to read the same file: pread sees the same page-cache page. */
		if (pread(fd, via_pread, sizeof(via_pread), 0) != (ssize_t)sizeof(via_pread))
			memset(via_pread, 0, sizeof(via_pread));

		printf("ftest file=%s pa=%#llx\n", path, (unsigned long long)pa);
		printf("ftest before(mapping)=");
		for (index = 0; index < (int)sizeof(before); ++index)
			printf(" %02x", before[index]);
		printf("\nftest after(mapping) =");
		for (index = 0; index < (int)sizeof(before); ++index)
			printf(" %02x", mapping[index]);
		printf("\nftest after(pread)   =");
		for (index = 0; index < (int)sizeof(via_pread); ++index)
			printf(" %02x", via_pread[index]);
		printf("\nftest pattern        =");
		for (index = 0; index < (int)sizeof(pattern); ++index)
			printf(" %02x", pattern[index]);
		printf("\nftest mapping_changed=%s pread_changed=%s\n",
		       memcmp(mapping, before, sizeof(before)) ? "yes" : "no",
		       memcmp(via_pread, before, sizeof(before)) ? "yes" : "no");

		/* Drop this page from the page cache and read again: if the content
		 * reverts to disk data, the kernel never marked the page dirty and
		 * will not write it back. */
		munmap(mapping, 4096);
		if (posix_fadvise(fd, 0, 4096, POSIX_FADV_DONTNEED) == 0) {
			uint8_t after_evict[8];

			if (pread(fd, after_evict, sizeof(after_evict), 0) ==
			    (ssize_t)sizeof(after_evict)) {
				printf("ftest after_evict    =");
				for (index = 0; index < (int)sizeof(after_evict); ++index)
					printf(" %02x", after_evict[index]);
				printf("\nftest persisted_to_disk=%s\n",
				       memcmp(after_evict, pattern, sizeof(pattern)) == 0
					   ? "yes" : "no");
			}
		} else {
			printf("ftest fadvise_dontneed=failed\n");
		}

		close(fd);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "odirect")) {
		const char *path;
		void *raw = NULL;
		uint8_t *aligned;
		int fd;
		ssize_t got;
		int index;

		if (argc != 3) {
			fprintf(stderr, "usage: %s odirect <path>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		path = argv[2];
		if (posix_memalign(&raw, 4096, 4096) != 0 || !raw) {
			close_window(ipc);
			return 1;
		}
		aligned = raw;
		memset(aligned, 0, 4096);
		fd = open(path, O_RDONLY | O_DIRECT | O_CLOEXEC);
		if (fd < 0) {
			printf("odirect: open failed (%s)\n", strerror(errno));
			free(raw);
			close_window(ipc);
			return 1;
		}
		got = read(fd, aligned, 4096);
		close(fd);
		if (got <= 0) {
			printf("odirect: read failed (%s)\n", strerror(errno));
			free(raw);
			close_window(ipc);
			return 1;
		}
		printf("odirect file=%s read=%d bytes=", path, (int)got);
		for (index = 0; index < 8 && index < (int)got; ++index)
			printf(" %02x", aligned[index]);
		printf("\n");
		free(raw);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "maps")) {
		unsigned pid;
		char path[64];
		char line[512];
		FILE *maps;

		if (argc < 3 || !(pid = (unsigned)strtoul(argv[2], NULL, 0))) {
			fprintf(stderr, "usage: %s maps <pid> [filter]\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		snprintf(path, sizeof(path), "/proc/%u/maps", pid);
		maps = fopen(path, "r");
		if (!maps) {
			printf("error: cannot open %s\n", path);
			close_window(ipc);
			return 1;
		}
		while (fgets(line, sizeof(line), maps)) {
			if (argc > 3 && !strstr(line, argv[3]))
				continue;
			fputs(line, stdout);
		}
		fclose(maps);
		close_window(ipc);
		return 0;
	}

	if (!strcmp(command, "load")) {
		struct stat st;
		uint8_t *blob;
		age_module_id_t module_id = 0;
		int fd;

		if (argc != 3) {
			fprintf(stderr, "usage: %s load <module.xox>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		fd = open(argv[2], O_RDONLY | O_CLOEXEC);
		if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0) {
			printf("error open %s: %s\n", argv[2], strerror(errno));
			close_window(ipc);
			return 1;
		}
		if ((uint64_t)st.st_size > AGE_IPC_CONTROL_DATA_SIZE) {
			printf("error module too large: %lld\n",
			       (long long)st.st_size);
			close(fd);
			close_window(ipc);
			return 1;
		}
		blob = malloc((size_t)st.st_size);
		if (!blob || read(fd, blob, (size_t)st.st_size) != st.st_size) {
			printf("error reading module\n");
			close(fd);
			close_window(ipc);
			return 1;
		}
		close(fd);
		response_size = sizeof(module_id);
		status = mailbox_call(ipc, AGE_IPC_XOX_LOAD, blob,
				      (uint32_t)st.st_size, &module_id,
				      sizeof(module_id), &response_size);
		printf("load status=%d id=%llu\n", status,
		       (unsigned long long)module_id);
		free(blob);
		close_window(ipc);
		return status == AGE_OK ? 0 : 1;
	}

	if (!strcmp(command, "unload")) {
		age_module_id_t module_id;

		if (argc != 3) {
			fprintf(stderr, "usage: %s unload <id>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		module_id = strtoull(argv[2], NULL, 0);
		status = mailbox_call(ipc, AGE_IPC_XOX_UNLOAD, &module_id,
				      sizeof(module_id), NULL, 0U, NULL);
		printf("unload status=%d\n", status);
		close_window(ipc);
		return status == AGE_OK ? 0 : 1;
	}

	if (!strcmp(command, "physpoke")) {
		uint64_t pa;
		uint8_t bytes[4096];
		uint32_t blen = 0;

		if (argc != 4 || parse_hex_bytes(argv[3], bytes, sizeof(bytes), &blen) != 0 || !blen) {
			fprintf(stderr, "usage: %s physpoke <pa> <hex-bytes>\n", argv[0]);
			close_window(ipc);
			return 2;
		}
		pa = strtoull(argv[2], NULL, 0);
		status = phys_write(ipc, pa, bytes, blen);
		printf("physpoke pa=%#llx len=%u status=%d\n",
		       (unsigned long long)pa, blen, status);
		close_window(ipc);
		return status == AGE_OK ? 0 : 1;
	}

	if (!strcmp(command, "call")) {
		struct age_uuid svc_uuid;
		uint32_t min_ver = 0x00010000U;
		uint32_t method_id;
		uint8_t *req_buf = NULL;
		uint32_t payload_len = 0;
		uint32_t resp_cap = 65536U;
		uint8_t *resp_buf = NULL;
		struct age_ipc_service_call hdr;

		if (argc < 4 || argc > 5) {
			fprintf(stderr, "usage: %s call <name|uuid> <method_id> [hex|@file]\n",
				argv[0]);
			close_window(ipc);
			return 2;
		}
		if (resolve_service(ipc, argv[2], &svc_uuid, &min_ver) != 0) {
			printf("call error: unknown service %s\n", argv[2]);
			close_window(ipc);
			return 1;
		}
		method_id = (uint32_t)strtoul(argv[3], NULL, 0);
		if (argc == 5 && argv[4][0] == '@') {
			struct stat st;
			int fd = open(argv[4] + 1, O_RDONLY | O_CLOEXEC);

			if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 0 ||
			    (uint64_t)st.st_size > 1024U * 1024U) {
				printf("call error: cannot read %s\n", argv[4] + 1);
				if (fd >= 0)
					close(fd);
				close_window(ipc);
				return 1;
			}
			payload_len = (uint32_t)st.st_size;
			req_buf = malloc(sizeof(hdr) + payload_len);
			if (!req_buf || (payload_len && read(fd, req_buf + sizeof(hdr), payload_len) != (ssize_t)payload_len)) {
				printf("call error: short read\n");
				free(req_buf);
				close(fd);
				close_window(ipc);
				return 1;
			}
			close(fd);
		} else if (argc == 5) {
			uint32_t max_hex = (uint32_t)(strlen(argv[4]) / 2U + 1U);

			req_buf = malloc(sizeof(hdr) + max_hex);
			if (!req_buf || parse_hex_bytes(argv[4], req_buf + sizeof(hdr),
							max_hex, &payload_len) != 0) {
				printf("call error: invalid hex payload\n");
				free(req_buf);
				close_window(ipc);
				return 1;
			}
		} else {
			req_buf = malloc(sizeof(hdr));
		}
		resp_buf = malloc(resp_cap);
		if (!req_buf || !resp_buf) {
			free(req_buf);
			free(resp_buf);
			close_window(ipc);
			return 1;
		}
		memset(&hdr, 0, sizeof(hdr));
		hdr.service_uuid = svc_uuid;
		hdr.minimum_version = min_ver;
		hdr.method_id = method_id;
		hdr.request_size = payload_len;
		hdr.response_capacity = resp_cap;
		memcpy(req_buf, &hdr, sizeof(hdr));
		response_size = resp_cap;
		status = mailbox_call(ipc, AGE_IPC_SERVICE_CALL, req_buf,
				      (uint32_t)(sizeof(hdr) + payload_len),
				      resp_buf, resp_cap, &response_size);
		printf("call service=%s method=%u status=%d resp_len=%u\n",
		       argv[2], method_id, status, response_size);
		if (status == AGE_OK && response_size)
			hexdump(resp_buf, response_size < 256U ? response_size : 256U);
		free(req_buf);
		free(resp_buf);
		close_window(ipc);
		return status == AGE_OK ? 0 : 1;
	}

	fprintf(stderr, "unknown command: %s\n", command);
	close_window(ipc);
	return 2;
}
