#define _GNU_SOURCE
#include "a7c2_201_menu.h"
#include "a7c2_201_menu_list.h"
#include "menu_example.h"
#include "native_menu_query.h"
#include "menu_native.h"
#include "experimental_menu.h"
#include "experimental_state.h"
#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* New host GNU headers redirect sscanf to C23; guest glibc2.25 exports this ABI. */
extern int __isoc99_sscanf(const char *, const char *, ...) __attribute__((format(scanf,2,3)));
extern void pilot_native_model_flush(void);

/* This backend is deliberately limited to the verified 2.01 primary-menu slice. */
#define NEW_ITEM 0x601u
#define NEW_TITLE 0x02fefff0u
#define INFO_SCREEN 0x220u
#define PRIMARY_CACHE 0x7cf5d68ul
#define PRESENTER_CACHE 0x7cee700ul
#define ITEM_PRESENTER_CACHE 0x7cfd510ul
#define GROUP7 (PRIMARY_CACHE+8+7*0xec8)
#define PAGE12 (PRIMARY_CACHE+12+7*0xec8+12*0xfc)
#define ITEM7 (PAGE12+12+7*8)
#define CURRENT_ITEM 0x7e68aa8ul
#define ORIGINAL_VALUE 0x7e82e70ul
#define PRESENTER_TABLE 0x7603168ul
#define CONTROLLER_ARENA 0x7603190ul
#define PRESENTER_VTABLE 0x5b08c00ul
#define CONTROLLER_VTABLE 0x5b20620ul
#define TEXT_UINT_SLOT 0x5bc1fe8ul
#define PAGE_VALUE_CALL 0x2001eb4ul
#define PAGE_FORMAT_CALL 0x1e0f990ul
#define ALIAS_CALL 0x1b6dcd8ul
#define REVERSE_CALL 0x1b6de94ul
#define ENTER_ON 0x0201000cu
#define ENTER_OFF 0x0201000du
#define MENU_ON 0x0201000fu

typedef void *(*factory_fn)(int32_t, void *, void *, int32_t, int32_t, int32_t);
typedef uint64_t (*member_fn)(void *, const void *);
typedef void (*exit_fn)(void *);
typedef void (*rebuild_fn)(void *);
typedef void (*update_fn)(void *, uint8_t);
typedef int32_t (*alias_fn)(void *, int32_t);
typedef const void *(*normal_fn)(void *, int32_t);
typedef uint32_t (*reverse_fn)(void *, int32_t);
typedef void (*build_fn)(void *, int32_t, void *);
typedef void (*text_id_fn)(void *, uint32_t);
typedef void (*text_bytes_fn)(void *, const char *);
typedef void (*model_lock_fn)(void *);

_Static_assert(sizeof(uintptr_t) == 8, "64-bit native ABI required");
_Static_assert(sizeof(struct menu_api_observation) == 72, "owned observation format changed");
MENU_API_EXPORT volatile struct menu_api_observation a7c2_menu_observation = {
    .magic = 0x31414e4du, .abi_version = 1
};

static uintptr_t base;
static menu_api_trace_fn native_trace;
static factory_fn original_factory;
static member_fn original_member;
static exit_fn original_exit;
static void (*original_root_enter)(void *, const void *);
static int menu_power_probes_prepare(void);
static void menu_power_probes_release(void);
static rebuild_fn original_rebuild;
static update_fn original_update;
static void (*original_formatter)(void *);
static alias_fn original_alias;
static normal_fn original_normal;
static reverse_fn original_reverse;
static build_fn original_builder;
static text_id_fn original_text_id;
static text_bytes_fn original_text_bytes;
static model_lock_fn lock_model, unlock_model;
/* Forward declarations supplied by the upstream project's private header.
 * The implementations live in a7c2_201_menu_list.inc, included at EOF. */
static void menu_list_root_entered(void *controller);
static const char *menu_list_text(uint32_t resource);
static int menu_list_owns(uint32_t raw);
static const void *menu_list_record(uint32_t raw);
static int menu_list_validate_catalog(void *util);
static void menu_list_input_release(unsigned int key, unsigned int status, unsigned long tid);
static int menu_list_prepare(void);
static void menu_list_release_unreferenced(void);

static unsigned char own_record[0xc0] __attribute__((aligned(8)));
static const int registry_enabled =
#if defined(A7C2_MENU_EMPTY_PAGE) || defined(A7C2_MENU_SETTINGS_INFO)
    0;
#else
    1;
#endif
static uint32_t encoded_value;
static unsigned int custom_scope, constructing, catalog_valid, install_attempted;
static void *active_presenter;
static uint32_t last_value_logged = 2, last_format_logged = 2;
static uintptr_t open_screen_hook_address;

MENU_API_EXPORT void a7c2_menu_set_open_screen_hook(unsigned long hook)
{
    open_screen_hook_address = (uintptr_t)hook;
}
static a7c2_menu_query_snapshot queried_menu;
struct menu_query_observation {
    uint32_t magic, abi_version, attempts, status;
    uint32_t segments, groups, group7_pages, page12_items;
    uint32_t last_raw, last_segment, snapshot_bytes, valid;
    uint64_t snapshot_fnv64, appfw_base, ui_tid;
};
_Static_assert(sizeof(struct menu_query_observation)==72,"query observation ABI v1");
MENU_API_EXPORT volatile struct menu_query_observation a7c2_menu_query_observation={
    .magic=0x31514e4du,.abi_version=1
};

struct patch {
    uintptr_t address;
    uint64_t before, after;
    unsigned int size, code, applied;
    int original_protection;
};
static struct patch patches[48];
static unsigned int patch_count, restoration_failed;

static void trace(const char *kind, const char *format, ...) {
    if (!native_trace)
        return;
    char text[320];
    va_list args;
    va_start(args, format);
    vsnprintf(text, sizeof text, format, args);
    va_end(args);
    native_trace(kind, text);
}

static uint64_t menu_text_hash(const char *text) {
    uint64_t hash=UINT64_C(14695981039346656037);
    for (const unsigned char *at=(const unsigned char *)text;*at;++at)
        hash=(hash^*at)*UINT64_C(1099511628211);
    return hash;
}

static void fault(unsigned int code, const char *operation) {
    a7c2_menu_observation.last_error = code;
    trace("MENU_API_ERROR ", "code=%u operation=%s", code, operation);
}

static uint32_t u32(uintptr_t address) {
    uint32_t value;
    memcpy(&value, (const void *)address, sizeof value);
    return value;
}

static uintptr_t pointer(uintptr_t address) {
    uintptr_t value;
    memcpy(&value, (const void *)address, sizeof value);
    return value;
}

static int protection(uintptr_t address, size_t size) {
    if (!address || !size || address > UINTPTR_MAX - size)
        return -1;
    FILE *maps = fopen("/proc/self/maps", "r");
    if (!maps)
        return -1;
    char line[512], permissions[5];
    unsigned long start, end;
    int result = -1;
    while (fgets(line, sizeof line, maps)) {
        if (__isoc99_sscanf(line, "%lx-%lx %4s", &start, &end, permissions) == 3 &&
                address >= start && address + size <= end) {
            result = (permissions[0] == 'r' ? PROT_READ : 0) |
                     (permissions[1] == 'w' ? PROT_WRITE : 0) |
                     (permissions[2] == 'x' ? PROT_EXEC : 0);
            break;
        }
    }
    fclose(maps);
    return result;
}

/* The callee entries live in appFw pages whose protection varies between
 * qemu runs: the page holding 0x287AE08 was r-x before and rw- in this run.
 * A hook stub only executes if that page is executable, so upgrade it and
 * remember the original protection for rollback/unload. */
struct exec_page_record {
    uintptr_t page;
    int protection;
    unsigned int uses;
};
static struct exec_page_record exec_pages[8];
static unsigned int exec_page_count;

static int ensure_executable(uintptr_t address)
{
    uintptr_t page = address & ~0xffful;
    int prot = protection(address, 16);
    unsigned int i;

    if (prot < 0)
        return -1;
    for (i = 0; i < exec_page_count; ++i) {
        if (exec_pages[i].page == page) {
            ++exec_pages[i].uses;
            return 0;
        }
    }
    if (exec_page_count >= sizeof exec_pages / sizeof exec_pages[0] ||
        mprotect((void *)page, 4096, prot | PROT_EXEC) != 0) {
        trace("MENU_API_INLINE ", "mprotect RX page %#lx failed errno=%d",
              (unsigned long)page, errno);
        return -1;
    }
    exec_pages[exec_page_count++] =
        (struct exec_page_record){page, prot, 1};
    trace("MENU_API_INLINE ", "enabled RX on page %#lx (%#x -> %#x)",
          (unsigned long)page, prot, prot | PROT_EXEC);
    return 0;
}

static void restore_executable_pages(void)
{
    unsigned int i, keep = 0;

    for (i = 0; i < exec_page_count; ++i) {
        if (exec_pages[i].uses > 1) {
            --exec_pages[i].uses;
            exec_pages[keep++] = exec_pages[i];
        } else {
            (void)mprotect((void *)exec_pages[i].page, 4096,
                           exec_pages[i].protection);
        }
    }
    exec_page_count = keep;
}

static void clear_instructions(uintptr_t begin, size_t length) {
#if defined(__aarch64__)
    uintptr_t ctr;
    __asm__ __volatile__("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t data_line = 4ul << ((ctr >> 16) & 15u);
    uintptr_t instruction_line = 4ul << (ctr & 15u);
    for (uintptr_t at = begin & ~(data_line - 1); at < begin + length; at += data_line)
        __asm__ __volatile__("dc cvau, %0" :: "r"(at) : "memory");
    __asm__ __volatile__("dsb ish" ::: "memory");
    for (uintptr_t at = begin & ~(instruction_line - 1); at < begin + length; at += instruction_line)
        __asm__ __volatile__("ic ivau, %0" :: "r"(at) : "memory");
    __asm__ __volatile__("dsb ish; isb" ::: "memory");
#else
    (void)begin; (void)length;
#endif
}

static int protected_write(uintptr_t address, const void *data, unsigned int size, unsigned int code,
                           int restore_protection) {
    uintptr_t page = address & ~0xffful;
    int mapped = protection(address, size);
    if (mapped < 0 || !(mapped & PROT_READ) || !(restore_protection & PROT_READ) ||
            size < 4 || size > 64 || (size & 3) || address + size > page + 4096)
        return -1;
    if (mprotect((void *)page, 4096, PROT_READ | PROT_WRITE) != 0)
        return -1;
    memcpy((void *)address, data, size);
    if (code)
        clear_instructions(address, size);
    /* Keep X on code pages.  restore_protection is the protection sampled
     * before ensure_executable(); on data-mapped code pages it can be rw-
     * without X, and restoring that verbatim turns our freshly written stub
     * into non-executable memory -> IABT on the next call. */
    int restore = restore_protection;
    if (code)
        restore |= PROT_EXEC;
    int restored = mprotect((void *)page, 4096, restore);
    return restored == 0 && memcmp((const void *)address, data, size) == 0 ? 0 : -1;
}

static int add_patch(uintptr_t address, uint64_t expected, uint64_t replacement,
                     unsigned int size, unsigned int code) {
    if (patch_count == sizeof patches / sizeof patches[0] || (address & (size - 1)) ||
            protection(address, size) < 0 ||
            (size == 4 ? u32(address) != (uint32_t)expected : pointer(address) != expected))
        return -1;
    patches[patch_count++] = (struct patch){address, expected, replacement, size, code, 0,
                                                  protection(address, size)};
    return 0;
}

static void rollback(void) {
    for (unsigned int index = patch_count; index; --index) {
        struct patch *p = &patches[index - 1];
        if (!p->applied)
            continue;
        if (memcmp((const void *)p->address, &p->before, p->size) == 0 &&
                protection(p->address, p->size) == p->original_protection) {
            p->applied = 0;
            continue;
        }
        if (protected_write(p->address, &p->before, p->size, p->code, p->original_protection) != 0) {
            restoration_failed = 1;
            fault(90, "restore-patch; native startup must stop");
        } else {
            p->applied = 0;
        }
    }
}

static int ui_thread(void) {
    return a7c2_menu_observation.ui_tid &&
           a7c2_menu_observation.ui_tid == (uint64_t)syscall(SYS_gettid);
}

static void clear_scope(void) {
    custom_scope = constructing = 0;
    active_presenter = 0;
    a7c2_menu_observation.presenter = 0;
    experimental_menu_reset_input();
}

static int presenter_valid(void *presenter) {
    uintptr_t p = (uintptr_t)presenter;
    return p && protection(p, 0x2b16) >= 0 && pointer(p) == base + PRESENTER_VTABLE &&
           pointer(base + PRESENTER_TABLE) == p;
}

static int scope_valid(void *controller) {
    return a7c2_menu_observation.installed && !a7c2_menu_observation.last_error && custom_scope && ui_thread() &&
           a7c2_menu_observation.screen == INFO_SCREEN &&
           (uintptr_t)controller == base + CONTROLLER_ARENA &&
           pointer((uintptr_t)controller) == base + CONTROLLER_VTABLE &&
           u32(base + CURRENT_ITEM) == NEW_ITEM && presenter_valid(active_presenter);
}

static const uint32_t *value_word(void) {
    if (!custom_scope || !ui_thread())
        return (const uint32_t *)(base + ORIGINAL_VALUE);
#if defined(A7C2_MENU_SETTINGS_INFO)
    ++a7c2_menu_observation.value_reads;
    return (const uint32_t *)(base + ORIGINAL_VALUE);
#endif
    uint32_t value = experimental_state_value();
    encoded_value = value ? 0x01000000u : 0;
    ++a7c2_menu_observation.value_reads;
    a7c2_menu_observation.value = value;
    a7c2_menu_observation.transitions = experimental_state_transitions();
    if (value != last_value_logged) {
        trace("MENU_API_VALUE ", "value=%u transitions=%u reads=%u", value,
              a7c2_menu_observation.transitions, a7c2_menu_observation.value_reads);
        last_value_logged = value;
    }
    return &encoded_value;
}

menu_api_status a7c2_native_menu_serial_text(char *out, size_t capacity) {
    uintptr_t target=(uintptr_t)out, source=base+ORIGINAL_VALUE;
    if (!out || capacity<9 || target>UINTPTR_MAX-capacity)
        return MENU_API_E_ARGUMENT;
    if (target<source+12 && source<target+capacity)
        return MENU_API_E_ARGUMENT;
    if (!a7c2_menu_observation.installed) return MENU_API_E_STATE;
    if (!ui_thread() || !catalog_valid || !lock_model || !unlock_model)
        return MENU_API_E_CONTEXT;
    int source_mode=protection(source,4), target_mode=protection(target,capacity);
    if (source_mode<0 || !(source_mode&PROT_READ) || target_mode<0 || !(target_mode&PROT_WRITE))
        return MENU_API_E_CONTEXT;
    unsigned char token[8] __attribute__((aligned(8)))={0};
    lock_model(token);
    uint32_t value=u32(source);
    unlock_model(token);
    char text[9];
    int length=snprintf(text,sizeof text,"%07X",__builtin_bswap32(value));
    if (length<0 || (size_t)length>=sizeof text) return MENU_API_E_RANGE;
    memcpy(out,text,(size_t)length+1);
    trace("MENU_API_SETTINGS_READ ","original-item=0x456 original-cache=1 model-lock=1 bytes=%d text-fnv=%#llx tid=%ld private-value-not-logged=1",
          length,(unsigned long long)menu_text_hash(text),syscall(SYS_gettid));
    return MENU_API_OK;
}

static void format_value(void *presenter) {
    original_formatter(presenter);
    if (!custom_scope || !ui_thread() || !presenter_valid(presenter))
        return;
#if defined(A7C2_MENU_SETTINGS_INFO)
    trace("MENU_API_SETTINGS_FORMAT ", "original-cache-and-formatter=1 private-value-not-logged=1");
    return;
#endif
    uint32_t word = u32((uintptr_t)presenter + 0xf68);
    uint32_t value = __builtin_bswap32(word);
#if defined(A7C2_MENU_EMPTY_PAGE)
    const char *label = "";
#else
    const char *label = experimental_menu_value_label(value);
#endif
    if (!label || value != experimental_state_value()) {
        fault(21, "presenter-value-not-reread");
        return;
    }
    /* The original formatter installed this nine-byte buffer in control3 already. */
    if (strlen(label) + 1 > 9) {
        fault(22, "value-label-too-long");
        return;
    }
    memset((unsigned char *)presenter + 0x2b0d, 0, 9);
    memcpy((unsigned char *)presenter + 0x2b0d, label, strlen(label));
    if (value != last_format_logged) {
        trace("MENU_API_FORMAT ", "value=%u presenter=%p original-buffer-used=1", value, presenter);
        last_format_logged = value;
    }
}

static void *feature_factory(int32_t layer, void *view, void *caution_getter,
                             int32_t constructor_layer, int32_t screen, int32_t orientation) {
    if (u32(base + CURRENT_ITEM) == NEW_ITEM && (layer != 0 || !ui_thread())) {
        clear_scope();
        fault(23, "unsupported-feature-owner-layer");
        return original_factory(layer, view, caution_getter, constructor_layer, screen, orientation);
    }
    if (layer != 0)
        return original_factory(layer, view, caution_getter, constructor_layer, screen, orientation);
    clear_scope();
    if (a7c2_menu_observation.installed && ui_thread() && u32(base + CURRENT_ITEM) == NEW_ITEM) {
        custom_scope = constructing = 1;
        ++a7c2_menu_observation.generation;
    }
    void *presenter = original_factory(layer, view, caution_getter, constructor_layer, screen, orientation);
    if (custom_scope) {
        if (!presenter_valid(presenter)) {
            clear_scope();
            fault(24, "factory-owner");
        } else {
            active_presenter = presenter;
            a7c2_menu_observation.presenter = (uintptr_t)presenter;
            trace("MENU_API_PAGE ", "generation=%u presenter=%p layer=0 scope=extension",
                  a7c2_menu_observation.generation, presenter);
        }
    }
    constructing = 0;
    return presenter;
}

static void feature_exit(void *controller) {
    clear_scope();
    original_exit(controller);
    trace("MENU_API_EXIT ", "controller=%p original-exit-forwarded=1", controller);
}

static uint64_t feature_member(void *controller, const void *event) {
    if (!event || !scope_valid(controller))
        return original_member(controller, event);
    uint32_t code = u32((uintptr_t)event + 8);
    if (code == ENTER_ON) {
#if defined(A7C2_MENU_EMPTY_PAGE) || defined(A7C2_MENU_SETTINGS_INFO)
        trace("MENU_API_READONLY_CONFIRM ", "no-business-action=1");
        return 1;
#endif
        ++a7c2_menu_observation.confirm_events;
        if (experimental_menu_confirm()) {
            void *presenter = (void *)pointer(base + PRESENTER_TABLE);
            if (!presenter_valid(presenter) || presenter != active_presenter) {
                fault(25, "refresh-owner");
                return 1;
            }
            original_rebuild(presenter);
            original_update(presenter, 1);
            ++a7c2_menu_observation.refreshes;
            a7c2_menu_observation.value = experimental_state_value();
            a7c2_menu_observation.transitions = experimental_state_transitions();
            trace("MENU_API_CONFIRM ", "value=%u transitions=%u refreshes=%u original-presenter=1",
                  a7c2_menu_observation.value, a7c2_menu_observation.transitions,
                  a7c2_menu_observation.refreshes);
        }
        return 1;
    }
    if (code == ENTER_OFF) {
        experimental_menu_reset_input();
        return original_member(controller, event);
    }
    if (code == MENU_ON)
        clear_scope();
    return original_member(controller, event);
}

static void feature_root_enter(void *controller, const void *previous_screen) {
    original_root_enter(controller,previous_screen);
    menu_list_root_entered(controller);
    ++a7c2_menu_query_observation.attempts;
    a7c2_menu_query_status status=a7c2_menu_query_read(&queried_menu,sizeof queried_menu);
    a7c2_menu_query_observation.status=(uint32_t)status;
    a7c2_menu_query_observation.valid=status==A7C2_MENU_QUERY_OK;
    if (status==A7C2_MENU_QUERY_OK) {
        a7c2_menu_query_observation.segments=queried_menu.total_display_segments;
        a7c2_menu_query_observation.groups=queried_menu.group_count;
        a7c2_menu_query_observation.group7_pages=queried_menu.groups[7].page_count;
        const a7c2_menu_query_page *page=&queried_menu.groups[7].pages[12];
        a7c2_menu_query_observation.page12_items=page->item_count;
        a7c2_menu_query_observation.last_raw=page->items[7].raw;
        a7c2_menu_query_observation.last_segment=page->items[7].segment;
        a7c2_menu_query_observation.snapshot_bytes=sizeof queried_menu;
        a7c2_menu_query_observation.appfw_base=base;
        a7c2_menu_query_observation.ui_tid=(uint64_t)syscall(SYS_gettid);
        uint64_t hash=UINT64_C(14695981039346656037);
        const unsigned char *bytes=(const unsigned char *)&queried_menu;
        for (size_t i=0;i<sizeof queried_menu;++i) hash=(hash^bytes[i])*UINT64_C(1099511628211);
        a7c2_menu_query_observation.snapshot_fnv64=hash;
    }
    trace("MENU_API_QUERY ","status=%u attempts=%u groups=%u segments=%u last=%#x native-lock-read=%u",
          (unsigned int)status,a7c2_menu_query_observation.attempts,
          a7c2_menu_query_observation.groups,a7c2_menu_query_observation.segments,a7c2_menu_query_observation.last_raw,
          status==A7C2_MENU_QUERY_OK);
}

static void set_text(void *sprite, uint32_t id) {
#if defined(A7C2_MENU_EMPTY_PAGE)
    if (custom_scope && ui_thread()) {
        original_text_bytes(sprite, "");
        trace("MENU_MINIMAL_TEXT ", "id=%#x empty=1 sprite=%p", id, sprite);
        return;
    }
#endif
    const char *text = menu_list_text(id);
    if (text) {
        original_text_bytes(sprite,text);
#if defined(A7C2_MENU_SETTINGS_PAGE)
        trace("MENU_API_SETTINGS_TEXT ", "resource=%#x bytes=%zu text-fnv=%#llx tid=%ld original-text-sprite=1",
              id,strlen(text),(unsigned long long)menu_text_hash(text),syscall(SYS_gettid));
#endif
        trace("MENU_API_TEXT ", "id=%#x owned-copy=1 sprite=%p", id,sprite);
        return;
    }
    if (id == NEW_TITLE) {
        if (!catalog_valid || !ui_thread()) {
            fault(26, "owned-text-outside-scope");
            return;
        }
        text = experimental_menu_title();
#if !defined(A7C2_MENU_SETTINGS_INFO)
    } else if (id == 0x021c6337u && custom_scope && ui_thread() &&
               (constructing || a7c2_menu_observation.screen == INFO_SCREEN))
        text = experimental_menu_page_title();
#else
    }
#endif
    if (text) {
        original_text_bytes(sprite, text);
        trace("MENU_API_TEXT ", "id=%#x owned-copy=1 sprite=%p", id, sprite);
    } else {
        original_text_id(sprite, id);
    }
}

static int primary_lookup_scope(void) {
    uint32_t screen = a7c2_menu_observation.screen;
    return catalog_valid && ui_thread() && (screen == 0 || screen == INFO_SCREEN ||
           screen == 0x2cb || screen == 0x343 || screen == 0x344 || screen == 0x346 ||
           (screen >= 0x2c8 && screen <= 0x2ca));
}

static int32_t alias_key(void *self, int32_t item) {
    if (a7c2_menu_observation.installed && primary_lookup_scope() &&
            ((uint32_t)item == NEW_ITEM || menu_list_owns((uint32_t)item)))
        return item;
    return original_alias(self, item);
}

static const void *normal_record(void *self, int32_t key) {
    if (a7c2_menu_observation.installed && primary_lookup_scope()) {
        const void *record=menu_list_record((uint32_t)key);
        if (record) return record;
        if ((uint32_t)key==NEW_ITEM) return own_record;
    }
    return original_normal(self, key);
}

static uint32_t reverse_item(void *self, int32_t key) {
    if (a7c2_menu_observation.installed && primary_lookup_scope() &&
            ((uint32_t)key == NEW_ITEM || menu_list_owns((uint32_t)key)))
        return (uint32_t)key;
    return original_reverse(self, key);
}

static int cache_append(uintptr_t cache) {
    static const uint32_t originals[7] = {0x446,0x44b,0x44f,0x450,0x452,0x456,0x457};
    if (!catalog_valid || !ui_thread() ||
            (cache != base+PRIMARY_CACHE && cache != base+PRESENTER_CACHE && cache != base+ITEM_PRESENTER_CACHE))
        return 0;
    unsigned char guard[8] __attribute__((aligned(8))) = {0};
    lock_model(guard);
    uintptr_t group = cache+8+7*0xec8, page = cache+12+7*0xec8+12*0xfc;
    uintptr_t entry7 = page+12+7*8;
    int result = -1;
    int writable = protection(cache, 0x7668);
    if (writable < 0 || (writable & (PROT_READ|PROT_WRITE)) != (PROT_READ|PROT_WRITE) ||
            u32(cache+4) != 8 || u32(group) != 13 || u32(cache+0x7648+7*4) != 7 ||
            u32(page) != 0x02006030 || u32(page+4) != 0x3d)
        goto done;
    uint32_t count = u32(page+8), total = u32(cache);
    if ((count != 7 && count != 8) || total == 0 || total == UINT32_MAX)
        goto done;
    for (unsigned int i = 0; i < 7; ++i)
        if (u32(page+12+i*8) != originals[i] || u32(page+16+i*8) != total-(count==8))
            goto done;
    if (count == 8) {
        if (u32(entry7) != NEW_ITEM || u32(entry7+4) != total)
            goto done;
        result = 0;
        goto done;
    }
    uint32_t old_entry[2];
    memcpy(old_entry, (const void *)entry7, sizeof old_entry);
    uint32_t entry[2] = {NEW_ITEM,total+1}, next = total+1, eight = 8;
    memcpy((void *)entry7, entry, sizeof entry);
    memcpy((void *)cache, &next, sizeof next);
    memcpy((void *)(page+8), &eight, sizeof eight);
    if (u32(entry7) != NEW_ITEM || u32(entry7+4) != next || u32(page+8) != 8 || u32(cache) != next) {
        memcpy((void *)entry7, old_entry, sizeof old_entry);
        memcpy((void *)cache, &total, sizeof total);
        memcpy((void *)(page+8), &count, sizeof count);
        goto done;
    }
    result = 1;
done:
    if (result >= 0) {
        if (cache == base+PRIMARY_CACHE)
            a7c2_menu_observation.primary_rows = 8;
        if (a7c2_menu_observation.last_error == 31 || a7c2_menu_observation.last_error == 32)
            a7c2_menu_observation.last_error = 0;
    }
    unlock_model(guard);
    if (result > 0)
        trace("MENU_API_ROW ", "item=%#x page=12 rows=8 original-rows-preserved=7 cache=appFw+%#lx",
              NEW_ITEM, (unsigned long)(cache-base));
    else if (result < 0)
        fault(31, "primary-cache-preflight");
    return result;
}

static int validate_catalog(void *self) {
    unsigned char guard[8] __attribute__((aligned(8))) = {0};
    lock_model(guard);
    int valid = pointer(base+0x7602fc8) == 1425 && pointer(base+0x7603118) == 1537 &&
        original_alias(self, NEW_ITEM) == 0x602 && original_reverse(self, NEW_ITEM) == 0xb81 &&
        original_normal(self, NEW_ITEM) == (const void *)(base+0x597ee10);
    unlock_model(guard);
    if (!valid) {
        fault(32, "runtime-new-id-conflict-or-catalog");
        return 0;
    }
    if (registry_enabled && !menu_list_validate_catalog(self))
        return 0;
    catalog_valid = 1;
    return 1;
}

static void build_tree(void *self, int32_t mode, void *cache) {
    original_builder(self, mode, cache);
    if (!a7c2_menu_observation.installed || mode != 0 ||
            ((uintptr_t)cache != base+PRIMARY_CACHE && (uintptr_t)cache != base+PRESENTER_CACHE &&
             (uintptr_t)cache != base+ITEM_PRESENTER_CACHE))
        return;
    if (validate_catalog(self))
        cache_append((uintptr_t)cache);
}

MENU_API_EXPORT void a7c2_menu_screen(unsigned int screen, unsigned long view, unsigned long tid) {
    if (!a7c2_menu_observation.installed)
        return;
    if (!a7c2_menu_observation.ui_tid)
        a7c2_menu_observation.ui_tid = tid;
    if (a7c2_menu_observation.ui_tid != tid)
        return;
    a7c2_menu_observation.screen = screen;
    if (!constructing && (screen == 0 || (screen >= 0x2c8 && screen <= 0x2ca)))
        clear_scope();
    if (screen == INFO_SCREEN || screen == 0x2cbu)
        trace("MENU_API_SCREEN ", "screen=%#x view=%#lx tid=%lu scope=%u", screen, view, tid, custom_scope);
}

MENU_API_EXPORT void a7c2_menu_input(unsigned int key, unsigned int status, unsigned long tid) {
    if (!a7c2_menu_observation.installed)
        return;
    if (!a7c2_menu_observation.ui_tid)
        a7c2_menu_observation.ui_tid = tid;
    if (tid != a7c2_menu_observation.ui_tid)
        return;
    menu_list_input_release(key,status,tid);
    if (key == 0x1ac && status == 0 && custom_scope &&
            a7c2_menu_observation.screen == INFO_SCREEN && u32(base+CURRENT_ITEM) == NEW_ITEM) {
        /* Original App32 release reaches this queue even when TACT_OFF is not delegated. */
        experimental_menu_reset_input();
        trace("MENU_API_RELEASE ", "raw-enter=0x1ac native-ui-tid=%lu latch-cleared=1", tid);
    }
    if (key == 0x1ab && status == 1 &&
            (a7c2_menu_observation.screen == 0 ||
             (a7c2_menu_observation.screen >= 0x2c8 && a7c2_menu_observation.screen <= 0x2ca))) {
        /* Original public wrappers construct this same single-vptr util on the stack. */
        uintptr_t util = base + 0x597d578;
        if (catalog_valid || validate_catalog(&util))
            cache_append(base+PRIMARY_CACHE);
    }
}

/* ------------------------------------------------------------------ *
 * Callee-side inline hooks.
 *
 * The upstream backend patched four `bl` sites to a veneer page placed
 * within +/-128 MB of all of them.  On the A7C II QEMU image appFw and
 * libObj are ~736 MB apart and no such page could be mapped, so the
 * install failed with -4.  Hook the four *callees* instead: a 16-byte
 * `ldr x16,#8; br x16; .quad hook` stub is written at each function
 * entry and the original prologue is relocated into a local RWX page.
 * PC-relative words in the prologue are re-encoded for the new address.
 * ------------------------------------------------------------------ */
#define A7C2_VALUE_WORD_ENTRY 0x0287AE08ull
#define A7C2_FORMATTER_ENTRY  0x023669C0ull
#define A7C2_ALIAS_ENTRY      0x01B66D8Cull
#define A7C2_REVERSE_ENTRY    0x01B66FD8ull

struct inline_hook {
    uintptr_t entry;
    uint32_t before[4];
    uint32_t stub[4];
    uintptr_t hook;
    uintptr_t trampoline;
    int tramp;
    unsigned applied;
};
static struct inline_hook inline_hooks[4];
static void *inline_page;

static void abs_stub(uint32_t out[4], uintptr_t target)
{
    out[0] = 0x58000050u;   /* ldr x16, #8 */
    out[1] = 0xd61f0200u;   /* br x16 */
    memcpy(&out[2], &target, sizeof(target));
}

/* A copied prologue can contain ADRP/ADR (and occasionally B/BL), so its
 * trampoline must stay close to the original code.  mmap(NULL,...) in qemu
 * returned a page ~5 GB away, outside ADRP's +/-4 GB range. */
static void *allocate_near_base(void)
{
    static const int64_t deltas[] = {
        -0x10000000ll, 0x10000000ll, -0x20000000ll, 0x20000000ll,
        -0x08000000ll, 0x08000000ll, -0x40000000ll, 0x40000000ll
    };
    for (unsigned i = 0; i < sizeof deltas / sizeof deltas[0]; ++i) {
        int64_t hint_i = (int64_t)base + deltas[i];
        if (hint_i < 0x10000)
            continue;
        void *p = mmap((void *)((uintptr_t)hint_i & ~0xffful), 4096,
                       PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                       -1, 0);
        if (p == MAP_FAILED)
            continue;
        int64_t distance = (int64_t)(uintptr_t)p - (int64_t)base;
        if (distance > -(1ll << 31) && distance < (1ll << 31))
            return p;
        munmap(p, 4096);
    }
    /* Hints can be ignored; explicitly probe the gaps in a +/-1 GB window. */
    {
        uintptr_t low = base > 0x40000000ul ? base - 0x40000000ul : 0x10000ul;
        uintptr_t high = base + 0x40000000ul;
        FILE *maps = fopen("/proc/self/maps", "r");
        if (maps) {
            char line[512];
            unsigned long start, end;
            uintptr_t previous = (low + 4095ul) & ~0xffful;
            while (fgets(line, sizeof line, maps)) {
                if (__isoc99_sscanf(line, "%lx-%lx", &start, &end) != 2)
                    continue;
                if (start > previous && previous <= high &&
                    start - previous >= 4096) {
                    void *p = mmap((void *)previous, 4096, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                    if (p != MAP_FAILED && (uintptr_t)p == previous)
                        { fclose(maps); return p; }
                    if (p != MAP_FAILED)
                        munmap(p, 4096);
                }
                if (end > previous)
                    previous = ((uintptr_t)end + 4095ul) & ~0xffful;
                if (previous > high)
                    break;
            }
            fclose(maps);
            if (previous <= high) {
                void *p = mmap((void *)previous, 4096, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (p != MAP_FAILED && (uintptr_t)p == previous)
                    return p;
                if (p != MAP_FAILED)
                    munmap(p, 4096);
            }
        }
    }
    return mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}

static uint32_t reencode_pc(uint32_t insn, uintptr_t pc, uintptr_t npc)
{
    uint32_t op = insn & 0x9F000000u;
    if (op == 0x90000000u || op == 0x10000000u) {
        uint64_t imm = (((uint64_t)(insn >> 5) & 0x7FFFFu) << 2) |
                       ((uint64_t)(insn >> 29) & 3u);
        if (imm & (1ull << 20))
            imm |= ~((1ull << 21) - 1u);
        if (op == 0x90000000u) {
            uintptr_t target = (pc & ~0xffful) + (uintptr_t)((int64_t)imm * 4096);
            int64_t delta = (int64_t)target - (int64_t)(npc & ~0xffful);
            uint32_t encoded;
            if ((delta & 0xfff) || delta < -(1ll << 32) || delta >= (1ll << 32))
                return 0;
            encoded = (uint32_t)(delta >> 12) & 0x1FFFFFu;
            return (insn & 0x9000001Fu) | ((encoded & 3u) << 29) |
                   ((encoded >> 2) << 5);
        }
        {
            uintptr_t target = pc + (uintptr_t)imm;
            int64_t delta = (int64_t)target - (int64_t)npc;
            uint32_t encoded;
            if (delta < -(1ll << 20) || delta >= (1ll << 20))
                return 0;
            encoded = (uint32_t)delta & 0x1FFFFFu;
            return (insn & 0x1F00001Fu) | ((encoded & 3u) << 29) |
                   ((encoded >> 2) << 5);
        }
    }
    if ((insn & 0xFC000000u) == 0x14000000u ||
        (insn & 0xFC000000u) == 0x94000000u) {
        int32_t imm = (int32_t)(insn << 6) >> 6;
        uintptr_t target = pc + ((uintptr_t)imm << 2);
        int64_t delta = (int64_t)target - (int64_t)npc;
        if ((delta & 3) || delta < -(1ll << 27) || delta >= (1ll << 27))
            return 0;
        return (insn & 0xFC000000u) | (uint32_t)((delta >> 2) & 0x03FFFFFFu);
    }
    return insn;
}

static void restore_inline_hooks(void)
{
    for (unsigned i = 0; i < 4; ++i) {
        struct inline_hook *h = &inline_hooks[i];
        if (!h->applied)
            continue;
        (void)protected_write(h->entry, h->before, 16, 1,
                              protection(h->entry, 16));
        h->applied = 0;
    }
    if (inline_page) {
        munmap(inline_page, 4096);
        inline_page = 0;
    }
    restore_executable_pages();
    original_formatter = (void (*)(void *))(base + A7C2_FORMATTER_ENTRY);
    original_alias = (alias_fn)(base + A7C2_ALIAS_ENTRY);
    original_reverse = (reverse_fn)(base + A7C2_REVERSE_ENTRY);
}

static int prepare_inline_hooks(void)
{
    static const uintptr_t entries[4] = {
        A7C2_VALUE_WORD_ENTRY, A7C2_FORMATTER_ENTRY,
        A7C2_ALIAS_ENTRY, A7C2_REVERSE_ENTRY
    };
    static const uint32_t expected[4][4] = {
        {0xD002AEA0u,0x91136000u,0x9140C800u,0x91266000u},
        {0xA9BC7BFDu,0x910003FDu,0xA90363F7u,0xF9401818u},
        {0xA9BC7BFDu,0x910003FDu,0xA90153F3u,0x90020094u},
        {0xB0020140u,0xF947CC03u,0x91002063u,0xF9400462u}
    };
    static const uintptr_t hooks[4] = {
        (uintptr_t)value_word, (uintptr_t)format_value,
        (uintptr_t)alias_key, (uintptr_t)reverse_item
    };
    static const int tramp[4] = {0, 1, 1, 1};
    unsigned i, j;

    inline_page = allocate_near_base();
    if (inline_page == MAP_FAILED) {
        inline_page = 0;
        trace("MENU_API_INLINE ", "trampoline mmap failed errno=%d", errno);
        return -1;
    }
    trace("MENU_API_INLINE ", "trampoline %p (appFw %#lx)", inline_page,
          (unsigned long)base);
    for (i = 0; i < 4; ++i) {
        struct inline_hook *h = &inline_hooks[i];
        uintptr_t trampoline = (uintptr_t)inline_page + i * 0x40u;
        uint32_t slot[8];
        int prot;

        h->entry = base + entries[i];
        h->hook = hooks[i];
        h->tramp = tramp[i];
        for (j = 0; j < 4; ++j) {
            h->before[j] = u32(h->entry + j * 4u);
            if (h->before[j] != expected[i][j]) {
                trace("MENU_API_INLINE ", "entry %u word %u mismatch %#x",
                      i, j, h->before[j]);
                restore_inline_hooks();
                return -1;
            }
            slot[j] = reencode_pc(h->before[j], h->entry + j * 4u,
                                  trampoline + j * 4u);
            if (!slot[j]) {
                trace("MENU_API_INLINE ", "reencode failed entry %u word %u", i, j);
                restore_inline_hooks();
                return -1;
            }
        }
        if (tramp[i])
            abs_stub(&slot[4], h->entry + 16u);
        memcpy((void *)trampoline, slot, tramp[i] ? 32u : 16u);
        abs_stub(h->stub, h->hook);
        if (ensure_executable(h->entry) != 0) {
            restore_inline_hooks();
            return -1;
        }
        prot = protection(h->entry, 16);
        if (prot < 0 || protected_write(h->entry, h->stub, 16, 1, prot) != 0) {
            trace("MENU_API_INLINE ", "patch entry %u failed", i);
            restore_inline_hooks();
            return -1;
        }
        h->applied = 1;
        h->trampoline = trampoline;
    }
    clear_instructions((uintptr_t)inline_page, 256);
    if (mprotect(inline_page, 4096, PROT_READ | PROT_EXEC) != 0) {
        trace("MENU_API_INLINE ", "mprotect RX failed errno=%d", errno);
        restore_inline_hooks();
        return -1;
    }
    original_formatter = (void (*)(void *))inline_hooks[1].trampoline;
    original_alias = (alias_fn)inline_hooks[2].trampoline;
    original_reverse = (reverse_fn)inline_hooks[3].trampoline;
    trace("MENU_API_INLINE ", "4 hooks at %p", inline_page);
    return 0;
}

static void release_inline_if_unreferenced(void)
{
    for (unsigned int i = 0; i < patch_count; ++i)
        if (patches[i].applied && patches[i].code)
            return;
    restore_inline_hooks();
}

MENU_API_EXPORT int a7c2_menu_install(unsigned long appfw_base, menu_api_trace_fn log) {
    if (a7c2_menu_observation.installed)
        return base == appfw_base ? 0 : -1;
    if (install_attempted)
        return -7;
    install_attempted = 1;
    native_trace = log;
    if (!appfw_base || appfw_base > UINTPTR_MAX-0x9000000ul || sysconf(_SC_PAGESIZE) != 4096)
        return -1;
    base = appfw_base;
    a7c2_menu_observation.appfw_base = base;
    original_factory = (factory_fn)(base+0x1e0f6e4);
    original_member = (member_fn)(base+0x18e56b8);
    original_exit = (exit_fn)(base+0x23668f8);
    original_root_enter = (void (*)(void *, const void *))(base+0x217cbd8);
    original_rebuild = (rebuild_fn)(base+0x1c772a0);
    original_update = (update_fn)(base+0x1e0f8d4);
    original_formatter = (void (*)(void *))(base+0x23669c0);
    original_alias = (alias_fn)(base+0x1b66d8c);
    original_normal = (normal_fn)(base+0x1b6ea38);
    original_reverse = (reverse_fn)(base+0x1b66fd8);
    original_builder = (build_fn)(base+0x1b5ac70);
    lock_model = (model_lock_fn)(base+0x2e06cc0);
    unlock_model = (model_lock_fn)(base+0x2e068cc);
    if (protection(base+0x5a21d80,0xc0) < 0 || protection(base+0x597d578,0x7b8) < 0 ||
            u32(base+0x5a21d80) != 0x021c6542 || u32(base+0x5a21d80+0x20) != INFO_SCREEN ||
            pointer(base+0x5a21d80+0x70) != base+0x1bf20e0 ||
            u32(base+0x1bf20e0) != 0x52800020 || u32(base+0x1bf20e4) != 0xd65f03c0 ||
            u32(base+0x5204420) != 0 || pointer(base+0x5921ef8) != 0 ||
            pointer(base+PRESENTER_VTABLE+0x10) != (uintptr_t)original_update ||
            pointer(base+PRESENTER_VTABLE+0x28) != (uintptr_t)original_rebuild)
        return -2;
    const unsigned int zero_slots[] = {0x78,0x80,0x98,0xa8,0xb0};
    for (unsigned int i=0;i<sizeof zero_slots/sizeof zero_slots[0];++i)
        if (pointer(base+0x5a21d80+zero_slots[i]))
            return -2;
    memcpy(own_record,(const void *)(base+0x5a21d80),sizeof own_record);
    uint32_t title = NEW_TITLE;
    memcpy(own_record,&title,sizeof title);
    void *obj = dlopen("libObj.so",RTLD_LAZY|RTLD_NOLOAD);
    if (!obj)
        return -3;
    original_text_id = (text_id_fn)dlsym(obj,"_ZN2ux6gfxeng10TextSprite9setStringEj");
    original_text_bytes = (text_bytes_fn)dlsym(obj,"_ZN2ux6gfxeng10TextSprite9setStringEPKc");
    Dl_info info;
    if (!original_text_id || !original_text_bytes || !dladdr((void *)original_text_id,&info) ||
            (uintptr_t)original_text_id != (uintptr_t)info.dli_fbase+0x171944 ||
            (uintptr_t)original_text_bytes != (uintptr_t)info.dli_fbase+0x171750) {
        dlclose(obj);
        return -3;
    }
    dlclose(obj); /* The original app's DT_NEEDED reference owns libObj for these callbacks. */
    uintptr_t old_text = pointer(base+TEXT_UINT_SLOT);
    if (old_text != base+0x165cfd0 && old_text != (uintptr_t)original_text_id)
        return -3;
    patch_count = 0;
#define SLOT(va, old, new) add_patch(base+(va),(uintptr_t)(old),(uintptr_t)(new),8,0)
    if (SLOT(0x5204410,original_factory,feature_factory) ||
            SLOT(0x5921ef0,original_member,feature_member) ||
            SLOT(0x5b20648,original_exit,feature_exit) ||
            SLOT(0x597d578+0x730,original_alias,alias_key) ||
            SLOT(0x597d578+0x18,original_normal,normal_record) ||
            SLOT(0x597d578+0x738,original_reverse,reverse_item) ||
            SLOT(0x597d578+0x7b0,original_builder,build_tree) ||
            add_patch(base+TEXT_UINT_SLOT,old_text,(uintptr_t)set_text,8,0)) {
        release_inline_if_unreferenced();
        return -5;
    }
#undef SLOT
    if (add_patch(base+0x5b13598,(uintptr_t)original_root_enter,(uintptr_t)feature_root_enter,8,0)) {
        release_inline_if_unreferenced();
        return -5;
    }
    if (registry_enabled && menu_list_prepare()!=0) {
        menu_list_release_unreferenced();
        release_inline_if_unreferenced();
        return -8;
    }
    if (menu_power_probes_prepare()!=0) {
        menu_power_probes_release();
        menu_list_release_unreferenced();
        release_inline_if_unreferenced();
        return -9;
    }
    for (unsigned int i=0;i<patch_count;++i) {
        patches[i].applied = 1;
        if (protected_write(patches[i].address,&patches[i].after,patches[i].size,patches[i].code,
                            patches[i].original_protection)) {
            rollback();
            if (!restoration_failed) {
                menu_list_release_unreferenced();
                menu_power_probes_release();
            }
            release_inline_if_unreferenced();
            return restoration_failed ? -90 : -6;
        }
    }
    /* Callee-side hooks are installed last so a failure can still roll the
     * data-slot patches back through the normal path. */
    if (prepare_inline_hooks() != 0) {
        rollback();
        menu_list_release_unreferenced();
        menu_power_probes_release();
        release_inline_if_unreferenced();
        return -4;
    }
    __atomic_store_n(&a7c2_menu_observation.installed,1,__ATOMIC_RELEASE);
    trace("MENU_API_INSTALL ", "patches=%u new-item=%#x own-state=1 native-template=%#x",patch_count,NEW_ITEM,INFO_SCREEN);
    return 0;
}

#include "a7c2_201_menu_list.inc"
#include "a7c2_201_menu_power.inc"
