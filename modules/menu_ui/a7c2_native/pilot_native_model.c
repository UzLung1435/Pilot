/* Pilot's semantic model for the A7C II native-menu backend.
 *
 * The native backend (a7c2_201_menu.c / .inc) owns all Sony interactions.  This
 * file only implements the menu_example_* contract it consumes, backed by the
 * Pilot module manifest already parsed by pilot_menu_ui_a7c2.c.
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "menu_api.h"
#include "menu_example.h"
#include "experimental_menu.h"
#include "experimental_state.h"
#include "native_menu_query.h"
#include "pilot_ui.h"

#define PILOT_MENU_ROWS 16u
/* Reserve 1..15 for the example model's own ids; keep every Pilot id <= 64. */
#define PILOT_ID_FIRST_MODULE 16u
#define PILOT_ID_OVERLAY (PILOT_ID_FIRST_MODULE + PILOT_MENU_ROWS)
#define PILOT_ID_REFRESH (PILOT_ID_OVERLAY + 1u)
#define PILOT_ID_OPTION_FIRST 40u

extern size_t pilot_a7c2_module_count(void);
extern const char *pilot_a7c2_module_name(size_t index);
extern int pilot_a7c2_module_disabled(size_t index);
extern int pilot_a7c2_module_set_disabled(size_t index, int disabled);
extern size_t pilot_a7c2_option_registry_count(void);
extern const char *pilot_a7c2_option_registry_module(size_t index);
extern PilotUiOption *pilot_a7c2_option_registry_options(size_t index);
extern size_t pilot_a7c2_option_registry_option_count(size_t index);

static menu_api registry;
static menu_api_snapshot listing;
static menu_api_info edit_info;
static menu_api_value preview_value;
static menu_api_handle edited;
static bool initialized, editing, rebuild_pending, overlay_on = true;
static uint32_t actions, state_value, state_transitions;
static void (*model_trace)(const char *, const char *);

void pilot_native_model_set_trace(void (*trace)(const char *, const char *))
{
    model_trace = trace;
}

static char module_labels[PILOT_MENU_ROWS][MENU_API_LABEL_MAX + 1u];
/* Direct-page labels: the verified A7C II architecture exposes the page's
 * rows at depth=1 (0x601 -> 0x642..).  Nested SUBMENU pages are not rendered
 * by the native presenter, so per-row labels carry the module name here. */
static char row_labels[MENU_API_NODE_LIMIT][MENU_API_LABEL_MAX + 1u];

static int on_text(void *unused, menu_api_value *value)
{
    (void)unused;
    snprintf(value->text, sizeof(value->text), "Pilot 0.1.0-a7c2");
    return 0;
}

/* A leaf in a module's option page is either the Enable toggle, one of the
 * module's registered PilotUiOption entries, or an action.  The binding lives
 * in static storage because menu_api copies userdata by value. */
struct pilot_option_binding {
    PilotUiOption *option;
    size_t module_index;
    unsigned enable_toggle;
    menu_api_option_def enum_options[MENU_API_OPTION_LIMIT];
};

static struct pilot_option_binding option_bindings[MENU_API_NODE_LIMIT];
static size_t option_binding_count;
static menu_api_handle model_handles[MENU_API_NODE_LIMIT];
static size_t model_handle_count;

static const char *trim_module_name(const char *name)
{
    if (!name)
        return "";
    if (!strncasecmp(name, "pilot_", 6))
        name += 6;
    /* qemu's manifest uses short file names: MNUI.so == pilot_menu_ui.so. */
    if (!strcasecmp(name, "MNUI") || !strcasecmp(name, "MNUI.so"))
        return "menu_ui";
    if (!strcasecmp(name, "CANVAS") || !strcasecmp(name, "CANVAS.so"))
        return "canvas";
    return name;
}

static int module_name_equal(const char *left, const char *right)
{
    size_t a, b;

    if (!strcasecmp(left, right))
        return 1;
    left = trim_module_name(left);
    right = trim_module_name(right);
    a = strlen(left);
    b = strlen(right);
    if (a >= 3 && !strcasecmp(left + a - 3, ".so"))
        a -= 3;
    if (b >= 3 && !strcasecmp(right + b - 3, ".so"))
        b -= 3;
    return a == b && !strncasecmp(left, right, a);
}

static PilotUiOption *find_module_options(size_t module_index, size_t *count)
{
    const char *name = pilot_a7c2_module_name(module_index);
    size_t i;

    *count = 0;
    if (!name)
        return NULL;
    for (i = 0; i < pilot_a7c2_option_registry_count(); ++i) {
        if (!module_name_equal(name, pilot_a7c2_option_registry_module(i)))
            continue;
        *count = pilot_a7c2_option_registry_option_count(i);
        return pilot_a7c2_option_registry_options(i);
    }
    return NULL;
}

static int option_get(void *userdata, menu_api_value *value)
{
    const struct pilot_option_binding *binding = userdata;

    if (!binding)
        return -1;
    if (binding->enable_toggle)
        value->number = pilot_a7c2_module_disabled(binding->module_index) ? 0 : 1;
    else if (binding->option)
        value->number = binding->option->value;
    else
        value->number = 0;
    return 0;
}

static int option_set(void *userdata, int64_t number)
{
    const struct pilot_option_binding *binding = userdata;
    PilotUiOption *option;

    if (!binding)
        return -1;
    if (binding->enable_toggle) {
        int rc = pilot_a7c2_module_set_disabled(binding->module_index,
                                                number == 0);
        return rc == -2 ? 0 : rc; /* global disable marker is not overridable */
    }
    option = binding->option;
    if (!option)
        return -1;
    if (option->kind == PILOT_UI_OPT_ENUM &&
        (number < 0 || (size_t)number >= option->choice_count))
        return -1;
    if (option->kind == PILOT_UI_OPT_BOOL)
        option->value = number ? 1 : 0;
    else
        option->value = (int32_t)number;
    if (option->on_change)
        option->on_change(option, option->user);
    return 0;
}

static int option_format(void *userdata, int64_t number, char *out, size_t size)
{
    const struct pilot_option_binding *binding = userdata;
    const PilotUiOption *option;
    const char *text = NULL;
    int count;

    if (!binding)
        return -1;
    option = binding->option;
    if (!option || binding->enable_toggle || option->kind == PILOT_UI_OPT_BOOL) {
        if (option && option->choices && option->choice_count >= 2)
            text = number ? option->choices[0] : option->choices[1];
        else
            text = number ? "on" : "off";
    } else if (option->kind == PILOT_UI_OPT_ENUM) {
        if (number >= 0 && (size_t)number < option->choice_count &&
            option->choices)
            text = option->choices[number];
        else
            text = "?";
    }
    if (!text) {
        count = snprintf(out, size, "%" PRId64, number);
        return count >= 0 && (size_t)count < size ? 0 : -1;
    }
    count = snprintf(out, size, "%s", text);
    return count >= 0 && (size_t)count < size ? 0 : -1;
}

static int option_action(void *userdata)
{
    const struct pilot_option_binding *binding = userdata;
    PilotUiOption *option;

    if (!binding || !binding->option)
        return 0;
    option = binding->option;
    ++option->value;
    if (option->on_change)
        option->on_change(option, option->user);
    return 0;
}

static int overlay_get(void *unused, menu_api_value *value)
{
    (void)unused;
    value->number = overlay_on ? 1 : 0;
    return 0;
}

static int overlay_set(void *unused, int64_t value)
{
    (void)unused;
    overlay_on = value != 0;
    return 0;
}

static int bool_format(void *unused, int64_t value, char *out, size_t size)
{
    (void)unused;
    const char *text = value ? "on" : "off";
    int count = snprintf(out, size, "%s", text);
    return count >= 0 && (size_t)count < size ? 0 : -1;
}

static int refresh_action(void *unused)
{
    (void)unused;
    ++actions;
    return 0;
}

void pilot_native_menu_refresh_modules(void)
{
    size_t i;
    size_t count = pilot_a7c2_module_count();

    if (count > PILOT_MENU_ROWS)
        count = PILOT_MENU_ROWS;
    for (i = 0; i < count; ++i) {
        const char *name = pilot_a7c2_module_name(i);
        snprintf(module_labels[i], sizeof(module_labels[i]), "%.48s",
                 name ? name : "(unknown)");
    }
    for (; i < PILOT_MENU_ROWS; ++i)
        module_labels[i][0] = '\0';
    state_value = (uint32_t)count;
    ++state_transitions;
}

uint32_t experimental_state_value(void) { return state_value; }
uint32_t experimental_state_transitions(void) { return state_transitions; }
void pilot_native_menu_set_value(uint32_t value) { state_value = value; }

const char *experimental_menu_title(void) { return "Pilot"; }
const char *experimental_menu_page_title(void) { return "Pilot Module"; }
const char *experimental_menu_value_label(uint32_t value)
{
    if (value < PILOT_MENU_ROWS) {
        static char label[24];
        snprintf(label, sizeof(label), "%u mods", value);
        return label;
    }
    return "Pilot";
}
void experimental_menu_reset_input(void) {}
int experimental_menu_confirm(void)
{
    uint32_t before = actions;
    ++actions;
    return actions != before;
}

a7c2_menu_query_status a7c2_menu_query_read(a7c2_menu_query_snapshot *out,
                                             size_t size)
{
    if (!out || size < sizeof(*out))
        return A7C2_MENU_QUERY_E_CONTEXT;
    memset(out, 0, sizeof(*out));
    return A7C2_MENU_QUERY_OK;
}

uint32_t menu_example_entry_id(void) { return MENU_EXAMPLE_PAGE; }

struct pilot_flat_def {
    menu_api_def def;
    uint32_t parent_id;
};

static menu_api_def *push_def(struct pilot_flat_def *items, size_t *count,
                              uint32_t id, uint32_t parent_id,
                              menu_api_kind kind, const char *label)
{
    menu_api_def *def;

    if (*count >= MENU_API_NODE_LIMIT)
        return NULL;
    def = &items[*count].def;
    memset(def, 0, sizeof(*def));
    memset(&items[*count].parent_id, 0, sizeof(items[*count].parent_id));
    def->id = id;
    def->kind = kind;
    def->label = label;
    items[*count].parent_id = parent_id;
    ++*count;
    return def;
}

menu_api_status menu_example_initialize(void)
{
    struct pilot_flat_def defs[MENU_API_NODE_LIMIT];
    menu_api_handle handles[MENU_API_NODE_LIMIT] = {0};
    menu_api_handle by_id[MENU_API_NODE_LIMIT + 1u] = {0};
    size_t count = 0, i, k;
    uint32_t next_id = PILOT_ID_OPTION_FIRST;
    size_t module_count = pilot_a7c2_module_count();
    menu_api_status status;
    menu_api_def *def;

    if (initialized)
        return MENU_API_OK;
    memset(defs, 0, sizeof(defs));
    memset(option_bindings, 0, sizeof(option_bindings));
    option_binding_count = 0;

    /* Top level mirrors Himpq's Pilot page: a module list with a version row. */
    push_def(defs, &count, MENU_EXAMPLE_GROUP, MENU_API_ROOT,
             MENU_API_GROUP, "Pilot");
    push_def(defs, &count, MENU_EXAMPLE_PAGE, MENU_EXAMPLE_GROUP,
             MENU_API_PAGE, "Pilot Module");

    /* Verified A7C II architecture: the entry page's rows are exposed at
     * depth=1 (0x601 -> 0x642..).  A nested SUBMENU page is NOT rendered by
     * the native presenter -- every earlier attempt to drill into depth=2
     * left the screen on the outer 0x2ca page.  Flatten the model: every
     * actionable row is a direct child of the entry PAGE, with the module
     * name folded into the label. */
    /* The native detail page shows 7 rows per screen.  Keep the direct page
     * to exactly that many actionable rows so it renders in one screen. */
    if (module_count > PILOT_MENU_ROWS)
        module_count = PILOT_MENU_ROWS;
    for (i = 0; i < module_count; ++i) {
        if (count >= 7u) break;
        PilotUiOption *options;
        size_t option_count;
        struct pilot_option_binding *binding;
        const char *mod = module_labels[i][0] ? module_labels[i] : "Module";

        if (count >= MENU_API_NODE_LIMIT ||
            option_binding_count >= MENU_API_NODE_LIMIT ||
            next_id >= MENU_API_NODE_LIMIT)
            break;

        /* One Enable toggle per module, directly on the entry page. */
        binding = &option_bindings[option_binding_count];
        memset(binding, 0, sizeof(*binding));
        binding->module_index = i;
        binding->enable_toggle = 1;
        {
            size_t label_index = count;
            snprintf(row_labels[label_index], MENU_API_LABEL_MAX, "%.48s: Enable", mod);
            def = push_def(defs, &count, next_id++, MENU_EXAMPLE_PAGE,
                           MENU_API_BOOL, row_labels[label_index]);
        }
        if (!def)
            break;
        def->userdata = binding;
        def->get = option_get;
        def->set = option_set;
        def->format = option_format;
        ++option_binding_count;

        options = find_module_options(i, &option_count);
        for (k = 0; options && k < option_count; ++k) {
            PilotUiOption *option = &options[k];
            menu_api_kind kind;

            if (option->kind == PILOT_UI_OPT_BOOL)
                kind = MENU_API_BOOL;
            else if (option->kind == PILOT_UI_OPT_ENUM)
                kind = MENU_API_ENUM;
            else if (option->kind == PILOT_UI_OPT_ACTION)
                kind = MENU_API_ACTION;
            else
                continue;
            if (count >= 7u ||
                next_id >= MENU_API_NODE_LIMIT ||
                option_binding_count >= MENU_API_NODE_LIMIT)
                break;
            if (kind == MENU_API_ENUM &&
                (!option->choices || !option->choice_count ||
                 option->choice_count > MENU_API_OPTION_LIMIT))
                continue;

            binding = &option_bindings[option_binding_count];
            memset(binding, 0, sizeof(*binding));
            binding->option = option;
            binding->module_index = i;
            {
                const char *text = kind == MENU_API_ACTION && option->action_text
                                       ? option->action_text
                                       : (option->label ? option->label : "Option");
                size_t label_index = count;
                snprintf(row_labels[label_index], MENU_API_LABEL_MAX, "%.48s: %.48s", mod, text);
                def = push_def(defs, &count, next_id++, MENU_EXAMPLE_PAGE,
                               kind, row_labels[label_index]);
            }
            if (!def)
                break;
            def->userdata = binding;
            if (kind == MENU_API_ACTION) {
                def->action = option_action;
            } else {
                def->get = option_get;
                def->set = option_set;
                def->format = option_format;
                if (kind == MENU_API_ENUM) {
                    for (size_t choice = 0; choice < option->choice_count;
                         ++choice) {
                        binding->enum_options[choice].value = (int64_t)choice;
                        binding->enum_options[choice].label =
                            option->choices[choice];
                        binding->enum_options[choice].enabled = true;
                    }
                    def->options = binding->enum_options;
                    def->option_count = option->choice_count;
                }
            }
            ++option_binding_count;
        }
    }

    if (count < 7u) {
        def = push_def(defs, &count, MENU_EXAMPLE_READONLY, MENU_EXAMPLE_PAGE,
                       MENU_API_READONLY, "Version");
        if (def)
            def->get = on_text;
    }
    if (count < 7u) {
        def = push_def(defs, &count, PILOT_ID_OVERLAY, MENU_EXAMPLE_PAGE,
                       MENU_API_BOOL, "Overlay");
        if (def) {
            def->get = overlay_get;
            def->set = overlay_set;
            def->format = bool_format;
        }
    }
    if (count < 7u) {
        def = push_def(defs, &count, PILOT_ID_REFRESH, MENU_EXAMPLE_PAGE,
                       MENU_API_ACTION, "Refresh");
        if (def)
            def->action = refresh_action;
    }

    status = menu_api_enter(&registry);
    if (status != MENU_API_OK)
        return status;
    for (i = 0; i < count; ++i) {
        defs[i].def.parent = defs[i].parent_id == MENU_API_ROOT
                                 ? MENU_API_ROOT
                                 : by_id[defs[i].parent_id];
        status = menu_api_register(&registry, &defs[i].def, &handles[i]);
        if (status != MENU_API_OK) {
            if (model_trace) {
                char message[160];
                snprintf(message, sizeof message,
                         "def %u id=%u kind=%u parent=%#llx status=%u",
                         (unsigned)i, defs[i].def.id,
                         (unsigned)defs[i].def.kind,
                         (unsigned long long)defs[i].def.parent,
                         (unsigned)status);
                model_trace("MENU_MODEL_REG ", message);
            }
            break;
        }
        by_id[defs[i].def.id] = handles[i];
    }
    if (status == MENU_API_OK) {
        memcpy(model_handles, handles, count * sizeof *handles);
        model_handle_count = count;
        initialized = true;
    } else {
        while (count > 1u) {
            menu_api_status removed = menu_api_unregister(&registry, handles[--count]);
            if (removed != MENU_API_OK)
                break;
        }
    }
    {
        menu_api_status left = menu_api_leave(&registry);
        return status == MENU_API_OK ? left : status;
    }
}

/* Modules register their PilotUiOption tables after the native menu has been
 * installed, so the frozen semantic tree has to be dropped and rebuilt before
 * the next list construction.  Refuse while any native controller/presenter
 * still pins the tree; the next closed-menu construction will freeze again. */
void pilot_native_model_invalidate(void)
{
    size_t i;
    menu_api_status status;

    if (!initialized)
        return;
    status = menu_api_enter(&registry);
    if (status != MENU_API_OK)
        return;
    for (i = model_handle_count; i > 0; --i) {
        status = menu_api_unregister(&registry, model_handles[i - 1u]);
        if (status != MENU_API_OK)
            break;
    }
    (void)menu_api_leave(&registry);
    if (status == MENU_API_OK) {
        initialized = false;
        model_handle_count = 0;
        edited = 0;
        editing = false;
        /* The tree is now empty: rebuild in place.  No consumer can pin it --
         * unregister() would have failed otherwise -- so this is safe here. */
        status = menu_example_initialize();
        rebuild_pending = status != MENU_API_OK;
        if (model_trace) {
            char message[96];
            snprintf(message, sizeof message,
                     status == MENU_API_OK ? "rebuilt after option registration" :
                                             "rebuild failed status=%u", (unsigned)status);
            model_trace("MENU_MODEL_INVALIDATE ", message);
        }
    } else {
        rebuild_pending = true;
        if (model_trace) {
            char message[96];
            snprintf(message, sizeof message, "deferred status=%u", (unsigned)status);
            model_trace("MENU_MODEL_INVALIDATE ", message);
        }
    }
}

/* Called by the list controller while fully detached, BEFORE it acquires a
 * semantic consumer.  A deferred invalidate (module registered options while
 * the menu was open) is retried here; on success invalidate() rebuilds in
 * place, so acquire() always sees a live tree. */
void pilot_native_model_flush(void)
{
    if (rebuild_pending)
        pilot_native_model_invalidate();
}

static menu_api_status enter(void)
{
    return initialized ? menu_api_enter(&registry) : MENU_API_E_STATE;
}
static menu_api_status leave(menu_api_status status)
{
    menu_api_status left = menu_api_leave(&registry);
    return status == MENU_API_OK ? left : status;
}
static menu_api_status find(uint32_t id, menu_api_handle *handle)
{
    if (!id) {
        *handle = MENU_API_ROOT;
        return MENU_API_OK;
    }
    return menu_api_find(&registry, id, handle);
}

menu_api_status menu_example_model_enter(menu_api **model)
{
    if (!model)
        return MENU_API_E_ARGUMENT;
    *model = NULL;
    menu_api_status status = enter();
    if (status == MENU_API_OK)
        *model = &registry;
    return status;
}
menu_api_status menu_example_model_leave(void)
{
    return initialized ? menu_api_leave(&registry) : MENU_API_E_STATE;
}
menu_api_status menu_example_children(uint32_t parent, menu_api_snapshot *snapshot)
{
    menu_api_handle handle;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    status = find(parent, &handle);
    if (status == MENU_API_OK)
        status = menu_api_snapshot_get(&registry, handle, snapshot);
    return leave(status);
}
menu_api_status menu_example_definitions(uint32_t parent, menu_api_info *items,
                                          size_t capacity, size_t *count)
{
    if (!count || (!items && capacity))
        return MENU_API_E_ARGUMENT;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    menu_api_handle handle, children[MENU_API_NODE_LIMIT];
    status = find(parent, &handle);
    if (status == MENU_API_OK)
        status = menu_api_children(&registry, handle, children,
                                   MENU_API_NODE_LIMIT, count);
    if (status == MENU_API_OK && items && capacity < *count)
        status = MENU_API_E_LIMIT;
    if (status == MENU_API_OK && items) {
        for (size_t i = 0; i < *count; ++i) {
            status = menu_api_describe(&registry, children[i], &items[i]);
            if (status != MENU_API_OK)
                break;
        }
    }
    return leave(status);
}
menu_api_status menu_example_consumer_acquire(void)
{
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    status = menu_api_leave(&registry);
    return status;
}
menu_api_status menu_example_consumer_release(void)
{
    return MENU_API_OK;
}
menu_api_status menu_example_describe(uint32_t id, menu_api_info *info)
{
    menu_api_handle handle;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    status = find(id, &handle);
    if (status == MENU_API_OK)
        status = menu_api_describe(&registry, handle, info);
    return leave(status);
}
menu_api_status menu_example_value(uint32_t id, menu_api_result *result)
{
    menu_api_handle handle;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    status = find(id, &handle);
    if (status == MENU_API_OK)
        status = menu_api_read(&registry, handle, result);
    return leave(status);
}
menu_api_status menu_example_invoke(uint32_t id, menu_api_result *result)
{
    menu_api_handle handle;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    status = find(id, &handle);
    if (status == MENU_API_OK)
        status = menu_api_invoke(&registry, handle, result);
    return leave(status);
}
static menu_api_status format_preview(void)
{
    if (edit_info.kind != MENU_API_BOOL)
        return MENU_API_E_TYPE;
    return bool_format(NULL, preview_value.number, preview_value.text,
                       sizeof(preview_value.text)) == 0
               ? MENU_API_OK
               : MENU_API_E_RANGE;
}
static void preview_result(menu_api_result *result)
{
    memset(result, 0, sizeof(*result));
    result->has_value = true;
    result->fresh = true;
    result->value = preview_value;
}
menu_api_status menu_example_edit_begin(uint32_t id, menu_api_result *preview)
{
    if (!preview)
        return MENU_API_E_ARGUMENT;
    memset(preview, 0, sizeof(*preview));
    if (editing)
        return MENU_API_E_BUSY;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    menu_api_handle handle;
    status = find(id, &handle);
    if (status == MENU_API_OK)
        status = menu_api_describe(&registry, handle, &edit_info);
    if (status == MENU_API_OK && edit_info.kind != MENU_API_BOOL)
        status = MENU_API_E_TYPE;
    if (status == MENU_API_OK)
        status = menu_api_snapshot_get(&registry, edit_info.parent, &listing);
    bool found = false;
    if (status == MENU_API_OK) {
        for (size_t i = 0; i < listing.count; ++i) {
            if (listing.rows[i].info.handle == handle) {
                found = true;
                if (!listing.rows[i].enabled)
                    status = MENU_API_E_DISABLED;
                else
                    preview_value = listing.rows[i].value;
                break;
            }
        }
        if (!found)
            status = MENU_API_E_HIDDEN;
    }
    if (status == MENU_API_OK) {
        edited = handle;
        status = format_preview();
        if (status == MENU_API_OK) {
            editing = true;
            preview_result(preview);
        }
    }
    return leave(status);
}
menu_api_status menu_example_edit_move(int direction, menu_api_result *preview)
{
    if (!preview || (direction != -1 && direction != 1))
        return MENU_API_E_ARGUMENT;
    memset(preview, 0, sizeof(*preview));
    if (!editing)
        return MENU_API_E_STATE;
    preview_value.number = direction > 0 ? 1 : 0;
    menu_api_status status = format_preview();
    preview_result(preview);
    preview->fresh = status == MENU_API_OK;
    return status;
}
menu_api_status menu_example_edit_commit(menu_api_result *result)
{
    if (!result)
        return MENU_API_E_ARGUMENT;
    if (!editing)
        return MENU_API_E_STATE;
    menu_api_status status = enter();
    if (status != MENU_API_OK)
        return status;
    status = menu_api_set(&registry, edited, preview_value.number, result);
    if (status == MENU_API_OK) {
        editing = false;
        edited = MENU_API_ROOT;
    }
    return leave(status);
}
menu_api_status menu_example_edit_cancel(void)
{
    if (!editing)
        return MENU_API_E_STATE;
    editing = false;
    edited = MENU_API_ROOT;
    memset(&preview_value, 0, sizeof(preview_value));
    return MENU_API_OK;
}
uint32_t menu_example_action_count(void) { return actions; }
void menu_example_storage_counts(uint32_t *saved, uint32_t *loaded)
{
    if (saved)
        *saved = 0;
    if (loaded)
        *loaded = 0;
}
