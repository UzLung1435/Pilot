#include "menu_example.h"
#if defined(A7C2_MENU_DEVELOPER)
#include "developer_menu.h"
#include "developer_state.h"
#endif
#if defined(A7C2_MENU_SETTINGS_PAGE)
#include "settings_pages.h"
#include "menu_native.h"
#endif
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

static menu_api registry;
static menu_api_snapshot listing;
static bool initialized, editing;
static menu_api_handle edited;
static menu_api_info edit_info;
static menu_api_value preview_value;
static menu_api_handle consumer_handles[MENU_API_NODE_LIMIT];
static size_t consumer_count;
static bool consumer_active;
static uint32_t actions, saves, reads, storage_request;
static int64_t visibility=1;
static bool saved_valid;
static menu_api_storage_image saved_values, storage_work;
static int request_save(void *unused) { (void)unused; storage_request=1; return 0; }
static int request_load(void *unused) { (void)unused; storage_request=2; return 0; }
static int save_memory(void *unused,const menu_api_storage_image *image) {
    (void)unused;
    if (image->schema!=MENU_API_STORAGE_SCHEMA || image->count>MENU_API_NODE_LIMIT) return -1;
    saved_values=*image; saved_valid=true; ++saves; return 0;
}
static int load_memory(void *unused,menu_api_storage_image *image) {
    (void)unused;
    if (!saved_valid) return -2;
    *image=saved_values; ++reads; return 0;
}
static const menu_api_storage_backend memory_backend={.save=save_memory,.load=load_memory};

static int bool_format(void *unused,int64_t value,char *out,size_t size) {
    (void)unused;
    int count=snprintf(out,size,"%s",value ? "开" : "关");
    return count>=0 && (size_t)count<size ? 0 : -1;
}
static int numeric_format(void *unused,int64_t value,char *out,size_t size) {
    (void)unused;
    int count=snprintf(out,size,"%" PRId64 "级",value);
    return count>=0 && (size_t)count<size ? 0 : -1;
}
static int info_text(void *unused, menu_api_value *value) {
    (void)unused;
    return snprintf(value->text,sizeof value->text,"原生菜单 API / 扩展自持状态") < 0 ? -1 : 0;
}
static int action(void *unused) { (void)unused; ++actions; return 0; }
static int action_count_text(void *unused,menu_api_value *value) {
    (void)unused;
    return snprintf(value->text,sizeof value->text,"%" PRIu32 "次",actions)<0 ? -1 : 0;
}
static int storage_state_text(void *unused,menu_api_value *value) {
    (void)unused;
    strcpy(value->text,saved_valid ? "已保存" : "未保存");
    return 0;
}
static int visibility_get(void *unused, menu_api_value *value) { (void)unused; value->number=visibility; return 0; }
static int visibility_set(void *unused, int64_t value) { (void)unused; visibility=value; return 0; }
static int conditional_visible(void *unused, bool *value) { (void)unused; *value=visibility!=0; return 0; }
static int disabled(void *unused, bool *value) { (void)unused; *value=false; return 0; }

#if defined(A7C2_MENU_SETTINGS_PAGE)
static int original_serial_text(void *unused, menu_api_value *value) {
    (void)unused;
    menu_api_status status=a7c2_native_menu_serial_text(value->text,sizeof value->text);
    if (status==MENU_API_E_STATE) {
        strcpy(value->text,"未读取");
        return 0;
    }
    return status==MENU_API_OK ? 0 : -(int)status;
}
#endif

uint32_t menu_example_entry_id(void) {
#if defined(A7C2_MENU_DEVELOPER)
    return 2;
#elif defined(A7C2_MENU_SETTINGS_PAGE)
    return MENU_SETTINGS_OPTIONS;
#else
    return 0;
#endif
}

menu_api_status menu_example_initialize(void) {
    if (initialized) return MENU_API_OK;
    const menu_api_option_def options[]={{0,"标准",true},{1,"柔和",true},{2,"禁用选项",false},{3,"鲜艳",true}};
    const menu_api_def definitions[]={
        {.id=MENU_EXAMPLE_GROUP,.kind=MENU_API_GROUP,.label="实验功能"},
        {.id=MENU_EXAMPLE_PAGE,.kind=MENU_API_PAGE,.label="功能示例"},
        {.id=MENU_EXAMPLE_BOOL,.kind=MENU_API_BOOL,.label="实验开关",.format=bool_format},
        {.id=MENU_EXAMPLE_ENUM,.kind=MENU_API_ENUM,.label="预览模式",.options=options,.option_count=4},
        {.id=MENU_EXAMPLE_NUMERIC,.kind=MENU_API_NUMERIC,.label="强度",.minimum=-10,.maximum=10,.step=1,.format=numeric_format},
        {.id=MENU_EXAMPLE_READONLY,.kind=MENU_API_READONLY,.label="信息",.get=info_text},
        {.id=MENU_EXAMPLE_MORE,.kind=MENU_API_SUBMENU,.label="更多"},
        {.id=MENU_EXAMPLE_ACTION,.kind=MENU_API_ACTION,.label="执行动作",.action=action},
        {.id=MENU_EXAMPLE_CONDITIONAL,.kind=MENU_API_READONLY,.label="条件条目",.get=info_text,.visible=conditional_visible},
        {.id=MENU_EXAMPLE_VISIBILITY,.kind=MENU_API_BOOL,.label="显示条件条目",.get=visibility_get,.set=visibility_set,.format=bool_format},
        {.id=MENU_EXAMPLE_DISABLED,.kind=MENU_API_ACTION,.label="禁用动作",.action=action,.enabled=disabled},
        {.id=MENU_EXAMPLE_SAVE,.kind=MENU_API_ACTION,.label="保存内存快照",.action=request_save},
        {.id=MENU_EXAMPLE_LOAD,.kind=MENU_API_ACTION,.label="恢复内存快照",.action=request_load},
        {.id=MENU_EXAMPLE_ACTION_COUNT,.kind=MENU_API_READONLY,.label="动作次数",.get=action_count_text},
        {.id=MENU_EXAMPLE_STORAGE_STATE,.kind=MENU_API_READONLY,.label="快照状态",.get=storage_state_text}
    };
    menu_api_handle registered[sizeof definitions/sizeof definitions[0]]={0};
    size_t count=0;
    menu_api_status status=menu_api_enter(&registry);
    if (status!=MENU_API_OK) return status;
#if defined(A7C2_MENU_DEVELOPER)
    status=developer_menu_register(&registry);
    if (status==MENU_API_OK) initialized=true;
    menu_api_status developer_left=menu_api_leave(&registry);
    return status==MENU_API_OK ? developer_left : status;
#endif
#if defined(A7C2_MENU_SETTINGS_PAGE)
    status=menu_settings_pages_register(&registry,original_serial_text,0);
    if (status==MENU_API_OK) initialized=true;
    menu_api_status page_left=menu_api_leave(&registry);
    return status==MENU_API_OK ? page_left : status;
#endif
    for (size_t i=0;i<sizeof definitions/sizeof definitions[0];++i) {
        menu_api_def def=definitions[i];
        if (def.id==MENU_EXAMPLE_PAGE) def.parent=registered[0];
        else if (def.id>=MENU_EXAMPLE_BOOL) def.parent=registered[def.id>=MENU_EXAMPLE_ACTION ? MENU_EXAMPLE_MORE-1 : MENU_EXAMPLE_PAGE-1];
        status=menu_api_register(&registry,&def,&registered[i]);
        if (status!=MENU_API_OK) break;
        ++count;
    }
    if (status!=MENU_API_OK) {
        while (count) {
            menu_api_status removed=menu_api_unregister(&registry,registered[--count]);
            if (removed!=MENU_API_OK) { status=removed; break; }
        }
    } else initialized=true;
    menu_api_status left=menu_api_leave(&registry);
    return status==MENU_API_OK ? left : status;
}

static menu_api_status enter(void) {
    return initialized ? menu_api_enter(&registry) : MENU_API_E_STATE;
}
static menu_api_status leave(menu_api_status status) {
    menu_api_status left=menu_api_leave(&registry);
    return status==MENU_API_OK ? left : status;
}
menu_api_status menu_example_model_enter(menu_api **model) {
    if (!model) return MENU_API_E_ARGUMENT;
    *model=0;
    menu_api_status status=enter();
    if (status==MENU_API_OK) *model=&registry;
    return status;
}
menu_api_status menu_example_model_leave(void) {
    return initialized ? menu_api_leave(&registry) : MENU_API_E_STATE;
}
static menu_api_status find(uint32_t id, menu_api_handle *handle) {
    if (!id) { *handle=MENU_API_ROOT; return MENU_API_OK; }
    return menu_api_find(&registry,id,handle);
}
menu_api_status menu_example_children(uint32_t parent, menu_api_snapshot *snapshot) {
    menu_api_handle handle;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    status=find(parent,&handle);
    if (status==MENU_API_OK) status=menu_api_snapshot_get(&registry,handle,snapshot);
    return leave(status);
}
menu_api_status menu_example_definitions(uint32_t parent, menu_api_info *items, size_t capacity, size_t *count) {
    if (!count || (!items && capacity)) return MENU_API_E_ARGUMENT;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    menu_api_handle handle, children[MENU_API_NODE_LIMIT];
    status=find(parent,&handle);
    if (status==MENU_API_OK) status=menu_api_children(&registry,handle,children,MENU_API_NODE_LIMIT,count);
    if (status==MENU_API_OK && items && capacity<*count) status=MENU_API_E_LIMIT;
    if (status==MENU_API_OK && items) {
        for (size_t i=0;i<*count;++i) {
            status=menu_api_describe(&registry,children[i],&items[i]);
            if (status!=MENU_API_OK) break;
        }
    }
    return leave(status);
}
menu_api_status menu_example_consumer_acquire(void) {
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    if (consumer_active) return leave(MENU_API_E_BUSY);
#if defined(A7C2_MENU_DEVELOPER)
    developer_state_invalidate();
#endif
    menu_api_handle parents[MENU_API_NODE_LIMIT+1]={MENU_API_ROOT};
    menu_api_handle children[MENU_API_NODE_LIMIT];
    size_t head=0,tail=1;
    while (status==MENU_API_OK && head<tail) {
        size_t count=0;
        status=menu_api_children(&registry,parents[head++],children,MENU_API_NODE_LIMIT,&count);
        for (size_t i=0;status==MENU_API_OK && i<count;++i) {
            menu_api_info info;
            status=menu_api_describe(&registry,children[i],&info);
            if (status!=MENU_API_OK) break;
            if (consumer_count==MENU_API_NODE_LIMIT) { status=MENU_API_E_LIMIT; break; }
            status=menu_api_pin(&registry,children[i]);
            if (status!=MENU_API_OK) break;
            consumer_handles[consumer_count++]=children[i];
            if (info.kind==MENU_API_GROUP || info.kind==MENU_API_PAGE || info.kind==MENU_API_SUBMENU) {
                if (tail==MENU_API_NODE_LIMIT+1) { status=MENU_API_E_LIMIT; break; }
                parents[tail++]=children[i];
            }
        }
    }
    if (status==MENU_API_OK) consumer_active=true;
    else while (consumer_count) {
        menu_api_status released=menu_api_unpin(&registry,consumer_handles[--consumer_count]);
        if (released!=MENU_API_OK) { status=released; break; }
    }
    return leave(status);
}
menu_api_status menu_example_consumer_release(void) {
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    if (!consumer_active) return leave(MENU_API_E_STATE);
    while (consumer_count) {
        status=menu_api_unpin(&registry,consumer_handles[consumer_count-1]);
        if (status!=MENU_API_OK) break;
        --consumer_count;
    }
    if (status==MENU_API_OK) consumer_active=false;
    return leave(status);
}
menu_api_status menu_example_describe(uint32_t id, menu_api_info *info) {
    menu_api_handle handle;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    status=find(id,&handle);
    if (status==MENU_API_OK) status=menu_api_describe(&registry,handle,info);
    return leave(status);
}
menu_api_status menu_example_value(uint32_t id, menu_api_result *result) {
    menu_api_handle handle;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    status=find(id,&handle);
    if (status==MENU_API_OK) status=menu_api_read(&registry,handle,result);
    return leave(status);
}
menu_api_status menu_example_invoke(uint32_t id, menu_api_result *result) {
    menu_api_handle handle;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    storage_request=0;
    status=find(id,&handle);
    if (status==MENU_API_OK) status=menu_api_invoke(&registry,handle,result);
    if (status==MENU_API_OK && storage_request) {
        menu_api_storage_result storage_result;
        if (storage_request==1)
            status=menu_api_storage_save(&registry,&memory_backend,&storage_work,&storage_result);
        else
            status=menu_api_storage_load(&registry,&memory_backend,&storage_work,&storage_result);
        result->callback_code=storage_result.callback_code;
    }
    storage_request=0;
    return leave(status);
}

static menu_api_status format_preview(void) {
    if (edit_info.kind==MENU_API_BOOL)
        return bool_format(0,preview_value.number,preview_value.text,sizeof preview_value.text)==0 ? MENU_API_OK : MENU_API_E_RANGE;
    if (edit_info.kind==MENU_API_NUMERIC)
        return numeric_format(0,preview_value.number,preview_value.text,sizeof preview_value.text)==0 ? MENU_API_OK : MENU_API_E_RANGE;
    for (size_t i=0;i<edit_info.option_count;++i) {
        menu_api_option option;
        menu_api_status status=menu_api_option_at(&registry,edited,i,&option);
        if (status!=MENU_API_OK) return status;
        if (option.value==preview_value.number) {
            memcpy(preview_value.text,option.label,strlen(option.label)+1);
            return MENU_API_OK;
        }
    }
    return MENU_API_E_RANGE;
}
static void preview_result(menu_api_result *result) {
    memset(result,0,sizeof *result);
    result->has_value=true;
    result->fresh=true;
    result->value=preview_value;
}
menu_api_status menu_example_edit_begin(uint32_t id, menu_api_result *preview) {
    if (!preview) return MENU_API_E_ARGUMENT;
    memset(preview,0,sizeof *preview);
    if (editing) return MENU_API_E_BUSY;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    menu_api_handle handle;
    menu_api_info info;
    status=find(id,&handle);
    if (status==MENU_API_OK) status=menu_api_describe(&registry,handle,&info);
    if (status==MENU_API_OK && info.kind!=MENU_API_BOOL && info.kind!=MENU_API_ENUM && info.kind!=MENU_API_NUMERIC)
        status=MENU_API_E_TYPE;
    if (status==MENU_API_OK) status=menu_api_snapshot_get(&registry,info.parent,&listing);
    bool found=false;
    if (status==MENU_API_OK) {
        for (size_t i=0;i<listing.count;++i) if (listing.rows[i].info.handle==handle) {
            found=true;
            if (!listing.rows[i].enabled) status=MENU_API_E_DISABLED;
            else preview_value=listing.rows[i].value;
            break;
        }
        if (!found) status=MENU_API_E_HIDDEN;
    }
    if (status==MENU_API_OK) {
        edited=handle; edit_info=info;
        status=format_preview();
        if (status==MENU_API_OK) { editing=true; preview_result(preview); }
    }
    return leave(status);
}
menu_api_status menu_example_edit_move(int direction, menu_api_result *preview) {
    if (!preview || (direction!=-1 && direction!=1)) return MENU_API_E_ARGUMENT;
    memset(preview,0,sizeof *preview);
    if (!editing) return MENU_API_E_STATE;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    int64_t old=preview_value.number, next=old;
    if (edit_info.kind==MENU_API_BOOL) next=direction>0 ? 1 : 0;
    else if (edit_info.kind==MENU_API_NUMERIC) {
        uint64_t distance=direction>0 ? (uint64_t)edit_info.maximum-(uint64_t)old : (uint64_t)old-(uint64_t)edit_info.minimum;
        if (distance<(uint64_t)edit_info.step) status=MENU_API_E_RANGE;
        else next=direction>0 ? old+edit_info.step : old-edit_info.step;
    } else {
        size_t current=edit_info.option_count;
        for (size_t i=0;i<edit_info.option_count;++i) {
            menu_api_option option;
            status=menu_api_option_at(&registry,edited,i,&option);
            if (status!=MENU_API_OK) break;
            if (option.value==old) current=i;
        }
        bool found=false;
        while (status==MENU_API_OK && current<edit_info.option_count &&
               (direction>0 ? current+1<edit_info.option_count : current>0)) {
            current=direction>0 ? current+1 : current-1;
            menu_api_option option;
            status=menu_api_option_at(&registry,edited,current,&option);
            if (status==MENU_API_OK && option.enabled) { next=option.value; found=true; break; }
        }
        if (status==MENU_API_OK && !found) status=MENU_API_E_RANGE;
    }
    if (status==MENU_API_OK) {
        preview_value.number=next;
        status=format_preview();
        if (status!=MENU_API_OK) preview_value.number=old;
    }
    preview_result(preview);
    preview->fresh=status==MENU_API_OK;
    return leave(status);
}
menu_api_status menu_example_edit_commit(menu_api_result *result) {
    if (!result) return MENU_API_E_ARGUMENT;
    if (!editing) return MENU_API_E_STATE;
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    status=menu_api_set(&registry,edited,preview_value.number,result);
    if (status==MENU_API_OK) { editing=false; edited=MENU_API_ROOT; }
    return leave(status);
}
menu_api_status menu_example_edit_cancel(void) {
    menu_api_status status=enter();
    if (status!=MENU_API_OK) return status;
    if (!editing) return leave(MENU_API_E_STATE);
    editing=false; edited=MENU_API_ROOT;
    memset(&preview_value,0,sizeof preview_value);
    return leave(MENU_API_OK);
}
uint32_t menu_example_action_count(void) { return actions; }
void menu_example_storage_counts(uint32_t *saved, uint32_t *loaded) {
    if (saved) *saved=saves;
    if (loaded) *loaded=reads;
}
