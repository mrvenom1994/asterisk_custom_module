/*** MODULEINFO
        <support_level>core</support_level>
 ***/

#include "asterisk.h"

//ASTERISK_FILE_VERSION(__FILE__, "$Revision$")

#include "asterisk/module.h"
#include "asterisk/channel.h"
#include "asterisk/app.h"
#include "asterisk/config.h"
#include "asterisk/cli.h"
#include "asterisk/pbx.h"
#include "asterisk/app.h"
#include "asterisk/lock.h"
#include "asterisk/strings.h"
#include "asterisk/musiconhold.h"
#include "asterisk/causes.h"
#include "asterisk/utils.h"
#include "asterisk/format_cap.h"
#include <asterisk/say.h>
#include <asterisk/linkedlists.h>
#include "asterisk/channel.h"
#include <asterisk/astobj2.h>
#include "asterisk/astobj2.h"
#include <asterisk/json.h>
#include "asterisk/logger.h"
#include "asterisk/stasis.h"
#include "asterisk/stasis_bridges.h"
#include "asterisk/stasis_message_router.h"
#include "asterisk/stasis_channels.h"
#include "asterisk/bridge.h"
#include "asterisk/bridge_channel.h"
#include "asterisk/bridge_basic.h"
#include "asterisk/manager.h"

/*** DOCUMENTATION
        <application name="WalkieTalkie" language="en_US">
                <synopsis>
                        Attempt to connect to another device or endpoint and bridge the call.
                </synopsis>
                <syntax>
                        <parameter name="Technology/Resource" required="false" argsep="&amp;">
                                <argument name="Technology/Resource" required="true">
                                        <para>Specification of the device(s) to dial.  These must be in the format of
                                        <literal>Technology/Resource</literal>, where <replaceable>Technology</replaceable>
                                        represents a particular channel driver, and <replaceable>Resource</replaceable>
                                        represents a resource available to that particular channel driver.</para>
                                </argument>
                                <argument name="Technology2/Resource2" required="false" multiple="true">
                                        <para>Optional extra devices to dial in parallel</para>
                                        <para>If you need more than one enter them as
                                        Technology2/Resource2&amp;Technology3/Resource3&amp;.....</para>
                                </argument>
                        </parameter>
                </syntax>
        </application>
***/

static const char app[] = "WalkieTalkie";   // Dialplan application name
static const char desc[] = "A Custom Application for Walkover Web Solution PVT LTD by Ajay Thakur";
static const char app_add_member[] = "AddMember";
static const char desc_add_member[] = "Add a member dynamically to WalkieTalkie context by Ajay Thakur";
static const char app_remove_member[] = "RemoveMember";
static const char desc_remove_member[] = "Remove a member dynamically to WalkieTalkie context Ajay Thakur";

// Globals loaded from WalkieTalkie.conf
static struct myapp_context *load_myapp_context_from_db(const char *ctxname);
static AST_RWLIST_HEAD_STATIC(contexts, myapp_context);
static struct myapp_context *find_myapp_context(const char *ctxname);
void walkietalkie_update_positions_on_bridge(struct ast_channel *chan);

struct myapp_caller {
    struct ast_channel *chan;
    struct timeval join_time;
    char *moh_class;
    int moh_length;
    int first_announcement_played;
    AST_LIST_ENTRY(myapp_caller) entry;
};

struct myapp_member {
    char *name;                      // e.g. "PJSIP/alice"
    char *interface;
    char *strategy;                   // 0 = linear, 1 = ringall
    char *status;
    AST_LIST_ENTRY(myapp_member) entry;
};

struct myapp_context {
    char *name;                      // e.g. "myteam"
    char *mohclass;
    int announcement;
    int moh_length;
    int is_realtime;
    ast_mutex_t lock;
    double average_call_duration;   // <- average of answered calls
    int total_answered_calls;       // <- number of answered calls
    char *member_status_json;
    time_t last_updated;

    struct ast_json *member_status_json_array;

    AST_LIST_HEAD(members, myapp_member) members;
  //  AST_LIST_HEAD_NOLOCK(, myapp_member) members;
    AST_RWLIST_ENTRY(myapp_context) entry;
    AST_LIST_HEAD_NOLOCK(, myapp_caller) callers;
};

void walkietalkie_update_positions_on_bridge(struct ast_channel *chan)
{
    if (!chan) {
        return;
    }

    /* Get the WalkieTalkie context name from bridged channel */
    const char *ctxname = pbx_builtin_getvar_helper(chan, "WALKIETALKIE_CONTEXT");
    if (!ctxname || ast_strlen_zero(ctxname)) {
        ast_log(LOG_DEBUG, "[WalkieTalkie] bridge hook: channel %s has no WALKIETALKIE_CONTEXT var\n",
                ast_channel_name(chan));
        return;
    }

    /* Find the context structure */
    struct myapp_context *c = find_myapp_context(ctxname);
    if (!c) {
        ast_log(LOG_DEBUG, "[WalkieTalkie] bridge hook: no context '%s' found for channel %s\n",
                ctxname, ast_channel_name(chan));
        return;
    }
    /* Mark the caller that just bridged with agent, without freeing it */
    ast_mutex_lock(&c->lock);
    struct myapp_caller *cur;
    AST_LIST_TRAVERSE(&c->callers, cur, entry) {
        if (cur && cur->chan == chan) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Marking bridged caller %s as inactive in context '%s'\n",
                    ast_channel_name(chan), ctxname);

            /* ✅ Do not free — just mark the entry so others ignore it */
            cur->chan = NULL;

            /* Optional: If your struct has an active flag, mark false */
            /* cur->active = 0; */
            break;
        }
    }
    ast_mutex_unlock(&c->lock);

     /* First pass: under lock, count remaining callers and copy their channel names.
     * We will update channel variables outside the lock to avoid holding locks
     * while calling channel-level functions. */
    struct myapp_caller *tmp;
    int count = 0;

    ast_mutex_lock(&c->lock);
    AST_LIST_TRAVERSE(&c->callers, tmp, entry) {
        if (!tmp || !tmp->chan)
            continue;
        /* Skip the caller that was just bridged (the provided 'chan') */
        if (tmp->chan == chan)
            continue;
        count++;
    }

    if (count == 0) {
        ast_mutex_unlock(&c->lock);
        ast_log(LOG_NOTICE, "[WalkieTalkie] bridge hook: no other callers in context '%s'\n", ctxname);
        return;
    }

    /* Allocate array for channel names */
    char **names = ast_calloc(count, sizeof(char *));
    if (!names) {
        ast_mutex_unlock(&c->lock);
        ast_log(LOG_ERROR, "[WalkieTalkie] bridge hook: memory alloc failed\n");
        return;
    }

    int idx = 0;
    AST_LIST_TRAVERSE(&c->callers, tmp, entry) {
        if (!tmp || !tmp->chan)
            continue;
        if (tmp->chan == chan)
            continue;

        /* Use ast_channel_name(tmp->chan) to get the current name (non-owned pointer).
         * Duplicate it so we can safely use it outside the lock. */
        const char *nm = ast_channel_name(tmp->chan);
        if (nm && *nm)
            names[idx++] = ast_strdup(nm);
        else
            names[idx++] = ast_strdup(""); /* placeholder (won't resolve later) */
    }
    ast_mutex_unlock(&c->lock);

    /* Second pass: update QUEUEPOSITION for each live channel (by name) */
    int updated = 0;
    for (int i = 0; i < count; i++) {
        if (!names[i] || !*names[i]) {
            ast_free(names[i]);
            continue;
        }

        struct ast_channel *target = ast_channel_get_by_name(names[i]);
        if (!target) {
            /* channel might have hung up — skip */
            ast_log(LOG_DEBUG, "[WalkieTalkie] bridge hook: channel '%s' not found (skipping)\n", names[i]);
            ast_free(names[i]);
            continue;
        }

        /* Build position string */
    char *pos_str = NULL;
    ast_asprintf(&pos_str, "%d", i + 1);
        if (pos_str) {
            pbx_builtin_setvar_helper(target, "QUEUEPOSITION", pos_str);
            ast_free(pos_str);
        }

        ast_log(LOG_NOTICE, "[WalkieTalkie] bridge hook: context='%s' -> set %s QUEUEPOSITION=%d\n",
                ctxname, ast_channel_name(target), i + 1);

        updated++;
        ast_channel_unref(target);
        ast_free(names[i]);
    }

    ast_free(names);

    ast_log(LOG_NOTICE, "[WalkieTalkie] bridge hook: updated %d caller(s) positions for context '%s'\n",
            updated, ctxname);
}


static int walkietalkie_manager_event_helper(int category, const char *event, char *content)
{

    static char first_leaver[256] = "";  /* store first channel that left */
    static int first_leaver_recorded = 0; /* flag to ensure we log once */

    /* We only care about BridgeEnter and BridgeLeave */
    if (!event)
        return 0;

    /* --------------------------
       BridgeEnter event (unchanged)
       -------------------------- */
    if (!strcasecmp(event, "BridgeEnter")) {

        /* 'content' is the raw AMI message body with headers like "Channel: PJSIP/..." */
        if (!content) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeEnter: no content\n");
            return 0;
        }

        /* Find the Channel header (simple parse) */
        char *chan_line = strstr(content, "\nChannel:");
        if (!chan_line)
            chan_line = strstr(content, "Channel:"); /* try start-of-content */

        if (!chan_line) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeEnter: Channel header not found\n");
            return 0;
        }

        /* Extract channel name safely */
        char chan_name[256] = { 0 };
        if (sscanf(chan_line, "%*[^:]: %255s", chan_name) != 1) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeEnter: cannot parse Channel header\n");
            return 0;
        }

        if (ast_strlen_zero(chan_name)) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeEnter: empty channel name\n");
            return 0;
        }

        ast_log(LOG_NOTICE, "[WalkieTalkie] BridgeEnter event: channel='%s'\n", chan_name);

        /* Look up live channel and call your update function (safe usage) */
        struct ast_channel *chan = ast_channel_get_by_name(chan_name);
        if (!chan) {
            ast_log(LOG_WARNING, "[WalkieTalkie] BridgeEnter: channel '%s' not found (maybe hungup)\n", chan_name);
            return 0;
        }

        walkietalkie_update_positions_on_bridge(chan);

        ast_channel_unref(chan);
        return 0;
    }

    /* --------------------------
       BridgeLeave event (new)
       -------------------------- */
    if (!strcasecmp(event, "BridgeLeave")) {

        if (!content) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeLeave: no content\n");
            return 0;
        }

        char *chan_line = strstr(content, "\nChannel:");
        if (!chan_line)
            chan_line = strstr(content, "Channel:");

        if (!chan_line) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeLeave: Channel header not found\n");
            return 0;
        }

        char chan_name[256] = { 0 };
        if (sscanf(chan_line, "%*[^:]: %255s", chan_name) != 1) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeLeave: cannot parse Channel header\n");
            return 0;
        }

        if (ast_strlen_zero(chan_name)) {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeLeave: empty channel name\n");
            return 0;
        }

        /* Only log the FIRST leaver */
        if (!first_leaver_recorded) {
            first_leaver_recorded = 1;
            ast_copy_string(first_leaver, chan_name, sizeof(first_leaver));
            ast_log(LOG_NOTICE, "[WalkieTalkie] BridgeLeave event: FIRST leaver='%s'\n", chan_name);

            pbx_builtin_setvar_helper(NULL, "DISCONNECTEDBY", first_leaver);

        } else {
            ast_log(LOG_DEBUG, "[WalkieTalkie] BridgeLeave event: '%s' (ignored, first was '%s')\n",
                    chan_name, first_leaver);
        }

        return 0;
    }
    return 0;
}


static struct manager_custom_hook walkietalkie_bridge_hook = {
    .helper = walkietalkie_manager_event_helper
};


static int load_config(void)
{
    struct ast_config *cfg;
    struct ast_variable *var;
    struct myapp_context *c;
    struct ast_flags flags = { 0 };
    const char *cat_name;

    cfg = ast_config_load("walkietalkie.conf", flags);
    if (!cfg || cfg == CONFIG_STATUS_FILEINVALID) {
        ast_log(LOG_ERROR, "[WalkieTalkie] Could not load walkietalkie.conf\n");
        return -1;
    }

    /* Clear old contexts before reloading */
    AST_RWLIST_WRLOCK(&contexts);
    while ((c = AST_RWLIST_REMOVE_HEAD(&contexts, entry))) {
        /* free members */
        struct myapp_member *m;
        while ((m = AST_LIST_REMOVE_HEAD(&c->members, entry))) {
            ast_free(m->name);
            ast_free(m->strategy);
            ast_free(m);
        }
        ast_mutex_destroy(&c->lock);
        ast_free(c->name);
        ast_free(c);
    }

    /* Browse categories by name (Asterisk 18 style) */
    for (cat_name = ast_category_browse(cfg, NULL);
         cat_name;
         cat_name = ast_category_browse(cfg, cat_name)) {

        struct ast_category *cat = ast_category_get(cfg, cat_name, NULL);
        if (!cat) {
            continue;
        }

        c = ast_calloc(1, sizeof(*c));
        if (!c) {
            continue;
        }
        c->name = ast_strdup(cat_name);
        AST_LIST_HEAD_INIT_NOLOCK(&c->members);
        AST_LIST_HEAD_INIT_NOLOCK(&c->callers);
        ast_mutex_init(&c->lock);


        /* Browse variables in this category */
        for (var = ast_variable_browse(cfg, cat_name);
             var;
             var = var->next) {

            if (!strcasecmp(var->name, "member")) {
                char *tmp_orig = ast_strdup(var->value);
                char *tmp = tmp_orig;

                if (!tmp_orig) {
                    continue;
                }

                char *tech = strsep(&tmp, ",");
                char *strategy = tmp;   /* tmp now points to strategy */

                struct myapp_member *m = ast_calloc(1, sizeof(*m));
                if (m) {
                    m->name = ast_strdup(tech);
                    m->strategy = ast_strdup(strategy ? strategy : "ringall");
                    AST_LIST_INSERT_TAIL(&c->members, m, entry);

                    ast_log(LOG_NOTICE,
                        "[WalkieTalkie] Loaded member '%s' with strategy '%s' in context '%s'\n",
                        m->name, m->strategy, c->name);
                }

                ast_free(tmp_orig);  /* free only the original pointer */
            } else if (!strcasecmp(var->name, "mohclass")) {
                if (c->mohclass) {
                    ast_free(c->mohclass);
                }
                c->mohclass = ast_strdup(var->value);
                ast_log(LOG_NOTICE, "[WalkieTalkie] Context '%s' using MOH class '%s'\n",
                        c->name, c->mohclass);
            }
        }

        AST_RWLIST_INSERT_TAIL(&contexts, c, entry);
    }

    AST_RWLIST_UNLOCK(&contexts);
    ast_config_destroy(cfg);
    return 0;
}

/* -------------------------------
 * Load realtime from database
 * ------------------------------- */
static void free_myapp_context(struct myapp_context *c) {
    struct myapp_member *m;
    if (!c) return;

    ast_free(c->name); c->name = NULL;
    ast_free(c->mohclass); c->mohclass = NULL;
    ast_json_unref(c->member_status_json_array);
    c->member_status_json_array = NULL;

    while ((m = AST_LIST_REMOVE_HEAD(&c->members, entry))) {
        ast_free(m);
    }

    ast_mutex_destroy(&c->lock);
    ast_free(c);
}

static struct myapp_context *load_realtime_myapp(const char *ctxname)
{
    struct ast_variable *rt_vars, *v;
    struct myapp_context *c;

    rt_vars = ast_load_realtime("myapp_contexts", "name", ctxname, SENTINEL);
    if (!rt_vars) {
        return NULL;
    }

    c = ast_calloc(1, sizeof(*c));   /* calloc ensures all fields = 0/NULL */
    if (!c) {
        ast_variables_destroy(rt_vars);
        return NULL;
    }

    c->name = ast_strdup(ctxname);
    AST_LIST_HEAD_INIT_NOLOCK(&c->members);
    c->is_realtime = 1;


    /* Parse top-level context fields */
    for (v = rt_vars; v; v = v->next) {
        if (!strcasecmp(v->name, "mohclass")) {
            if (!ast_strlen_zero(v->value)) {
                c->mohclass = ast_strdup(v->value);
            }
        } else if (!strcasecmp(v->name, "announcement")) {
            if (v->value && !ast_strlen_zero(v->value) && !strcasecmp(v->value, "yes")) {
                c->announcement = 1;  // Only store 1 if value is "yes"
            } else {
                c->announcement = 0;  // Store 0 if blank, "no", or NULL
            }
        } else if (!strcasecmp(v->name, "moh_length")) {
            if (!ast_strlen_zero(v->value)) {
                c->moh_length = atoi(v->value);
            }
        }
    }

    ast_variables_destroy(rt_vars);

    /* Load members from realtime */
    struct ast_config *member_cfg;

    member_cfg = ast_load_realtime_multientry("myapp_members", "name", ctxname, SENTINEL);
    if (member_cfg) {
        const char *cat = NULL;

        while ((cat = ast_category_browse(member_cfg, cat))) {
            struct ast_variable *mv;
            struct myapp_member *m = ast_calloc(1, sizeof(*m));
            if (!m)
                continue;

            for (mv = ast_variable_browse(member_cfg, cat); mv; mv = mv->next) {
                if (!strcasecmp(mv->name, "interface")) {
                    if (!ast_strlen_zero(mv->value)) {
                        m->interface = ast_strdup(mv->value);
                        m->name = ast_strdup(mv->value);
                    }
                } else if (!strcasecmp(mv->name, "strategy")) {
                    if (!ast_strlen_zero(mv->value)) {
                    m->strategy = ast_strdup(mv->value);
                    }
                }
            }
            if (m->interface) {
                ast_log(LOG_NOTICE, "[WalkieTalkie] Loaded member from DB: name=%s interface=%s strategy=%s\n",
                    m->name, m->interface, m->strategy ? m->strategy : "default");
                AST_LIST_INSERT_TAIL(&c->members, m, entry);
                ast_log(LOG_NOTICE, "[WalkieTalkie] Loaded member: %s (%s)\n",
                    m->interface, m->strategy ? m->strategy : "default");
            } else {
                ast_free(m);
            }
        }
        ast_config_destroy(member_cfg);
    }

    return c;

}

static struct myapp_context *find_myapp_context(const char *ctxname)
{
    struct myapp_context *c = NULL;

    AST_RWLIST_RDLOCK(&contexts);
    AST_RWLIST_TRAVERSE(&contexts, c, entry) {
        if (!strcasecmp(c->name, ctxname)) {
            AST_RWLIST_UNLOCK(&contexts);
            return c;
        }
    }
    AST_RWLIST_UNLOCK(&contexts);
    return NULL;
}

static time_t get_context_last_updated_from_db(const char *ctxname)
{
    struct ast_config *cfg = ast_load_realtime_multientry("myapp_contexts", "name", ctxname, SENTINEL);
    const char *last_updated_str;
    time_t last_updated = 0;

    if (!cfg)
        return 0;

    last_updated_str = ast_variable_retrieve(cfg, ctxname, "last_updated");

    if (last_updated_str) {
        struct tm tm_time = {0};
        if (strptime(last_updated_str, "%Y-%m-%d %H:%M:%S", &tm_time)) {
            last_updated = mktime(&tm_time);
        } else {
            last_updated = (time_t)atoi(last_updated_str); // fallback if numeric
        }
    }

    ast_config_destroy(cfg);
    return last_updated;
}

static struct myapp_context *reload_myapp_context_if_changed(struct myapp_context *c, const char *ctxname)
{
    time_t db_last_updated = get_context_last_updated_from_db(ctxname);


    if (db_last_updated > c->last_updated) {
        ast_log(LOG_NOTICE,
            "[WalkieTalkie] Detected DB update for '%s' (old=%ld, new=%ld) — reloading context\n",
            ctxname, (long)c->last_updated, (long)db_last_updated);

        /* Load latest config from DB */
        struct ast_config *cfg = ast_load_realtime_multientry("myapp_contexts", "name", ctxname, SENTINEL);
        if (cfg) {
            const char *new_mohclass = ast_variable_retrieve(cfg, ctxname, "mohclass");
            const char *new_announcement = ast_variable_retrieve(cfg, ctxname, "announcement");
            const char *new_moh_length = ast_variable_retrieve(cfg, ctxname, "moh_length");

            ast_mutex_lock(&c->lock);

            /* Safely update mohclass */
            if (new_mohclass && !ast_strlen_zero(new_mohclass)) {
                ast_free(c->mohclass);
                c->mohclass = ast_strdup(new_mohclass);
            }

            /* Update announcement */
            if (new_announcement && !ast_strlen_zero(new_announcement))
                c->announcement = atoi(new_announcement);

            /* Update MOH length */
            if (new_moh_length && !ast_strlen_zero(new_moh_length))
                c->moh_length = atoi(new_moh_length);

                /* Update last_updated field */
            c->last_updated = db_last_updated;

            ast_mutex_unlock(&c->lock);

            ast_config_destroy(cfg);
        }
    }

    return c;
}

static struct myapp_context *load_myapp_context_from_db(const char *ctxname)
{
    struct myapp_context *c = NULL;
    struct ast_config *cfg = NULL;
    const char *mohclass = NULL;
    const char *announcement = NULL;
    const char *moh_length = NULL;
    const char *last_updated_str = NULL;

    if (ast_strlen_zero(ctxname)) {
        return NULL;
    }

    /* Load context from realtime DB */
    cfg = ast_load_realtime_multientry("myapp_contexts", "name", ctxname, SENTINEL);
    if (!cfg) {
        ast_log(LOG_WARNING, "[WalkieTalkie] Could not load context '%s' from DB\n", ctxname);
        return NULL;
    }

    /* Allocate and init struct */
    c = ast_calloc(1, sizeof(*c));
    if (!c) {
        ast_log(LOG_WARNING, "[WalkieTalkie] Memory allocation failed for context '%s'\n", ctxname);
        ast_config_destroy(cfg);
        return NULL;
    }

    c->name = ast_strdup(ctxname);
    ast_mutex_init(&c->lock);

    /* Read MOH and other fields */

    mohclass = ast_variable_retrieve(cfg, ctxname, "mohclass");
    if (!mohclass)
        mohclass = ast_variable_retrieve(cfg, "general", "mohclass");

    announcement = ast_variable_retrieve(cfg, ctxname, "announcement");
    if (!announcement)
        announcement = ast_variable_retrieve(cfg, "general", "announcement");

    moh_length = ast_variable_retrieve(cfg, ctxname, "moh_length");
    if (!moh_length)
        moh_length = ast_variable_retrieve(cfg, "general", "moh_length");

    last_updated_str = ast_variable_retrieve(cfg, ctxname, "last_updated");
    if (!last_updated_str)
        last_updated_str = ast_variable_retrieve(cfg, "general", "last_updated");

    ast_log(LOG_NOTICE, "[WalkieTalkie] New Updated value is............. \n");
    ast_log(LOG_NOTICE, "[WalkieTalkie] DB lookup for '%s': mohclass='%s'\n",
        ctxname, mohclass ? mohclass : "(null)");

    if (mohclass) {
        c->mohclass = ast_strdup(mohclass);
    } else {
        c->mohclass = ast_strdup("default");
    }

    if (announcement) {
        c->announcement = atoi(announcement); // if stored as integer ID
    } else {
        c->announcement = 0;
    }

    if (moh_length) {
        c->moh_length = atoi(moh_length);
    }else{
        c->moh_length = 20;
    }

    ast_log(LOG_NOTICE, "[WalkieTalkie] DB lookup for '%s': mohclass='%s'\n",
        ctxname, mohclass ? mohclass : "(null)");

    c->mohclass = ast_strdup(mohclass ? mohclass : "default");
    c->announcement = announcement ? atoi(announcement) : 0;
    c->moh_length = moh_length ? atoi(moh_length) : 20;

    if (last_updated_str) {
        c->last_updated = (time_t)atoi(last_updated_str);
    } else {
        c->last_updated = time(NULL);
    }

    AST_RWLIST_WRLOCK(&contexts);
    AST_RWLIST_INSERT_TAIL(&contexts, c, entry);
    AST_RWLIST_UNLOCK(&contexts);

    ast_config_destroy(cfg);

    ast_log(LOG_NOTICE,
        "[WalkieTalkie] Loaded context '%s' from DB (mohclass='%s', last_updated=%ld)\n",
        ctxname, c->mohclass, (long)c->last_updated);

    return c;
}

static int myapp_add_member_exec(struct ast_channel *chan, const char *data)
{
    char *parse = ast_strdupa(data);
    char *ctxname, *interface, *strategy;

    if (ast_strlen_zero(data)) {
        ast_log(LOG_WARNING, "[WalkieTalkie] AppAddMember: Missing arguments!\n");
        return -1;
    }

    ctxname = strsep(&parse, ",");
    interface = strsep(&parse, ",");
    strategy = strsep(&parse, ",");

    if (ast_strlen_zero(ctxname) || ast_strlen_zero(interface)) {
        ast_log(LOG_WARNING, "[WalkieTalkie] AppAddMember: Invalid args (context,interface[,strategy])\n");
        return -1;
    }

    if (ast_strlen_zero(strategy)) {
        strategy = "ringall";
    }

    /* <-- Use RT-friendly loader here -->
       This will fetch the context from DB if not in memory */
    struct myapp_context *c = find_myapp_context(ctxname);
    if (!c) {
        c = load_myapp_context_from_db(ctxname);
        if (!c) {
            ast_log(LOG_WARNING, "[WalkieTalkie] Context '%s' not found even in DB\n", ctxname);
            return -1;
        }
    } else {
        ast_log(LOG_WARNING, "[WalkieTalkie] Context '%s' ajay......found even in DB\n",ctxname);
        c = reload_myapp_context_if_changed(c, ctxname);
    }
    ast_mutex_lock(&c->lock);

    // Check if member already exists
    struct myapp_member *m;
    AST_LIST_TRAVERSE(&c->members, m, entry) {
        if (!strcasecmp(m->name, interface)) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Member '%s' already exists in context '%s'\n", interface, ctxname);
            ast_mutex_unlock(&c->lock);
            return 0; // Already exists, do not add
        }
    }

    // Add new member
    c->member_status_json_array = ast_json_array_create();

    if (!c->member_status_json_array) {
        ast_log(LOG_WARNING, "[MYAPP] Failed to create member_status_json_array\n");
        ast_free(c);
        return -1;
    }
    m = ast_calloc(1, sizeof(*m));
    m->status = ast_strdup("IDLE");
    if (!m) {
        ast_log(LOG_WARNING, "[WalkieTalkie] Memory allocation failed for new member\n");
        ast_mutex_unlock(&c->lock);
        return -1;
    }

    m->name = ast_strdup(interface);
    m->strategy = ast_strdup(strategy);

    AST_LIST_INSERT_TAIL(&c->members, m, entry);
    ast_mutex_unlock(&c->lock);

    ast_log(LOG_NOTICE, "[WalkieTalkie] Added member '%s' with strategy '%s' to context '%s'\n",
            interface, strategy, ctxname);

    return 0;
}

/* -------------------------------------------------
 * RemoveMember() — remove a member dynamically
 * Usage: RemoveMember(context,interface)
 * ------------------------------------------------- */
static int myapp_remove_member_exec(struct ast_channel *chan, const char *data)
{
    char *parse = ast_strdupa(data);
    char *ctxname, *interface;

    if (ast_strlen_zero(data)) {
        ast_log(LOG_WARNING, "[WalkieTalkie] RemoveMember: Missing arguments!\n");
        return -1;
    }

    ctxname = strsep(&parse, ",");
    interface = strsep(&parse, ",");

    if (ast_strlen_zero(ctxname) || ast_strlen_zero(interface)) {
        ast_log(LOG_WARNING, "[WalkieTalkie] RemoveMember: Invalid args (context,interface)\n");
        return -1;
    }

    struct myapp_context *c = find_myapp_context(ctxname);
    if (!c) {
        ast_log(LOG_WARNING, "[WalkieTalkie] Context '%s' not found\n", ctxname);
        return -1;
    }

    struct myapp_member *m;
    int removed = 0;

    ast_mutex_lock(&c->lock);
    AST_LIST_TRAVERSE_SAFE_BEGIN(&c->members, m, entry) {
        if (!strcasecmp(m->name, interface)) {
            AST_LIST_REMOVE_CURRENT(entry);
            ast_log(LOG_NOTICE, "[WalkieTalkie] Removed member '%s' from context '%s'\n", m->name, c->name);
            ast_free(m->name);
            ast_free(m->strategy);
            ast_free(m);
            removed = 1;
            break;
        }
    }
    AST_LIST_TRAVERSE_SAFE_END;
    ast_mutex_unlock(&c->lock);

    if (!removed) {
        ast_log(LOG_NOTICE, "[WalkieTalkie] Member '%s' not found in context '%s'\n", interface, c->name);
    }

    return 0;
}

static int get_caller_position(struct myapp_context *c, struct ast_channel *chan)
{
    if (!c || !chan)
        return -1;

    /* 🔹 Step 1: Try to read from QUEUEPOSITION variable (updated by bridge hook) */
    const char *pos_var = pbx_builtin_getvar_helper(chan, "QUEUEPOSITION");
    if (pos_var && !ast_strlen_zero(pos_var)) {
        int var_pos = atoi(pos_var);
        if (var_pos > 0) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Using QUEUEPOSITION=%d from channel var for %s\n",
                    var_pos, ast_channel_name(chan));
            return var_pos;
        }
    }

    /* 🔹 Step 2: Fallback to in-memory traversal if no var found */
    int pos = 1;
    struct myapp_caller *tmp;

    ast_mutex_lock(&c->lock);
    ast_log(LOG_NOTICE, "[WalkieTalkie] Calculating position from list for channel: %s\n", ast_channel_name(chan));

    AST_LIST_TRAVERSE(&c->callers, tmp, entry) {
        if (!tmp || !tmp->chan)
            continue;

        if (tmp->chan == chan) {
            ast_mutex_unlock(&c->lock);
            ast_log(LOG_NOTICE, "[WalkieTalkie] Found caller at position %d in list\n", pos);
            return pos;
        }
        pos++;
    }

    ast_mutex_unlock(&c->lock);
    ast_log(LOG_NOTICE, "[WalkieTalkie] Caller %s not found in list, returning -1\n", ast_channel_name(chan));
    return -1;
}


static int get_estimated_hold_time(struct myapp_context *c, struct myapp_caller *mc) {
    int pos = get_caller_position(c, mc->chan);
    if (pos < 1) pos = 1;

    double avg = (c->average_call_duration > 0) ? c->average_call_duration : 30.0; // default 30s

    // Estimate = (people ahead) × average duration - time already waited
    double waited = ast_tvdiff_ms(ast_tvnow(), mc->join_time) / 1000.0;
    int estimate = (int)((pos - 1) * avg - waited);
    if (estimate < 0) estimate = 5;  // minimum estimate
    return estimate;
}

static void play_announcement(struct ast_channel *chan,
                              struct myapp_context *c,
                              const char *mohclass,
                              int hold_time_sec, int position)
{
    ast_moh_stop(chan);
    // ✅ Recalculate latest position just before playing
    int new_pos = get_caller_position(c, chan);
    if (new_pos <= 0)
        new_pos = position;  // fallback if caller not found
    position = new_pos;

    ast_log(LOG_NOTICE, "[WalkieTalkie] Playing announcement (hold=%d sec) and position=%d (recalculated)\n",
            hold_time_sec, position);

    ast_log(LOG_NOTICE, "[WalkieTalkie] Playing announcement  (hold=%d sec) and poistion=%d\n", hold_time_sec, position);
    if (position == 1){
        ast_stream_and_wait(chan, "queue-youarenext", "");
        ast_stream_and_wait(chan, "queue-thankyou", "");
    }else{
        ast_stream_and_wait(chan, "queue-thereare", "");
        ast_say_number(chan, position, "", ast_channel_language(chan), NULL);
        ast_stream_and_wait(chan, "queue-callswaiting", "");
        ast_stream_and_wait(chan, "queue-holdtime", "");
        ast_say_number(chan, hold_time_sec, "", ast_channel_language(chan), NULL);
        ast_stream_and_wait(chan, "queue-seconds", "");
        ast_stream_and_wait(chan, "queue-thankyou", "");
    }
    ast_moh_start(chan, mohclass, NULL);
}

static void set_custom_dialstatus(struct ast_channel *chan, int is_bridge) {
    int hangupcause = ast_channel_hangupcause(chan);
    const char *dialstatus = pbx_builtin_getvar_helper(chan, "DIALSTATUS");
    char custom_status[64] = "";

    if (!dialstatus) dialstatus = "UNKNOWN";

    if (hangupcause == 16 && is_bridge) {
        snprintf(custom_status, sizeof(custom_status), "ANSWER");
    } else if (hangupcause == 17) {
        snprintf(custom_status, sizeof(custom_status), "BUSY");
    } else if (hangupcause == 18 || hangupcause == 19) {
        snprintf(custom_status, sizeof(custom_status), "NOANSWER");
    } else if (hangupcause == 34 || hangupcause == 41 || hangupcause == 47) {
        snprintf(custom_status, sizeof(custom_status), "CONGESTION");
    } else if (hangupcause >= 1 && hangupcause <= 6) {
        snprintf(custom_status, sizeof(custom_status), "UNAVAILABLE");
    } else if (dialstatus && !strcasecmp(dialstatus, "ANSWER")) {
        snprintf(custom_status, sizeof(custom_status), "ANSWER");
    }else {
        snprintf(custom_status, sizeof(custom_status), "CANCEL");
    }

    pbx_builtin_setvar_helper(chan, "WALKIETALKIE_DIALSTATUS", custom_status);

    ast_log(LOG_NOTICE, "[WalkieTalkie] HangupCause=%d, DIALSTATUS=%s → %s\n",
            hangupcause, dialstatus, custom_status);
}

/* Append an already-constructed cycle object to the context array and log */
static void memberstatus_append_cycle(struct myapp_context *c, struct ast_json *cycle_obj)
{
    if (!c || !cycle_obj)
        return;

    if (!c->member_status_json_array) {
        c->member_status_json_array = ast_json_array_create();
        if (!c->member_status_json_array) {
            ast_log(LOG_WARNING, "[MYAPP] Failed to create member_status_json_array\n");
            return;
        }
    }

    struct ast_json *copy = ast_json_deep_copy(cycle_obj);
    if (copy) {
        ast_json_array_append(c->member_status_json_array, copy);
        ast_log(LOG_NOTICE, "[MYAPP] memberstatus_append_cycle(): Array now has entries has new array\n");
    }

    /* Print current full array for debug */
    char *dump = ast_json_dump_string_format(c->member_status_json_array, AST_JSON_COMPACT);
    if (dump) {
        ast_log(LOG_NOTICE, "[MYAPP] Member status JSON array are: %s\n", dump);
        ast_json_free(dump);
    }
}

static void memberstatus_reset_array(struct myapp_context *c)
{
    if (!c)
        return;

    if (c->member_status_json_array) {
        ast_json_unref(c->member_status_json_array);
        c->member_status_json_array = NULL;
    }

    c->member_status_json_array = ast_json_array_create();
    if (!c->member_status_json_array) {
        ast_log(LOG_WARNING, "[MYAPP] Failed to create member_status_json_array\n");
    } else {
        ast_log(LOG_NOTICE, "[MYAPP] Cleared member_status_json_array for new call\n");
    }
}

/* Main context runner — builds one cycle object per loop and appends it once */
static int run_myapp_context(struct ast_channel *chan, struct myapp_context *c) {
    struct myapp_member *m;
    struct myapp_member *answering_member = NULL;
    int is_bridge = 0;

    if (!chan || !c)
        return -1;

    struct myapp_caller *mc = ast_calloc(1, sizeof(*mc));
    if (!mc) {
        ast_log(LOG_WARNING, "[WalkieTalkie] Failed to allocate caller\n");
        return -1;
    }
    mc->chan = chan;
    mc->join_time = ast_tvnow();
    mc->first_announcement_played = 0;

    ast_mutex_lock(&c->lock);
    AST_LIST_INSERT_TAIL(&c->callers, mc, entry);
   pbx_builtin_setvar_helper(chan, "WALKIETALKIE_CONTEXT", c->name);
   // pbx_builtin_setvar_helper(chan, "WALKIETALKIE_CONTEXT", c->name);
    ast_mutex_unlock(&c->lock);
    ast_log(LOG_NOTICE, "[WalkieTalkie] Caller added to queue '%s'\n", c->name);

    // Reset JSON array for new call
    memberstatus_reset_array(c);

    ast_log(LOG_NOTICE, "[WalkieTalkie] Changed......MOH..... class: %s\n", c->mohclass);
    const char *mohclass = c->mohclass ? c->mohclass : "default";
    ast_channel_lock(chan);
    ast_channel_musicclass_set(chan, mohclass);
    ast_channel_unlock(chan);
    ast_log(LOG_NOTICE, "[WalkieTalkie] Starting MOH with class: %s\n", mohclass);
    ast_moh_start(chan, mohclass, NULL);

    int loop_count = 0;

    /* --- Determine which linkedid to use for call traces --- */
    const char *ivr_linkedid = pbx_builtin_getvar_helper(chan, "IVR_FLOW_LINKEDID");
    const char *chan_linkedid = pbx_builtin_getvar_helper(chan, "CHANNEL(linkedid)");
    const char *linkedid = NULL;

    if (ivr_linkedid && !ast_strlen_zero(ivr_linkedid)) {
        linkedid = ivr_linkedid;
        ast_log(LOG_NOTICE, "[WalkieTalkie] Using IVR_FLOW_LINKEDID=%s for call trace key\n", linkedid);
    } else if (chan_linkedid && !ast_strlen_zero(chan_linkedid)) {
        linkedid = chan_linkedid;
        ast_log(LOG_NOTICE, "[WalkieTalkie] Using channel linkedid=%s for call trace key (no IVR_FLOW_LINKEDID)\n", linkedid);
    } else {
        linkedid = ast_channel_uniqueid(chan);
        ast_log(LOG_NOTICE, "[WalkieTalkie] No IVR_FLOW_LINKEDID or channel linkedid, fallback=%s\n", linkedid);
    }

    /* Root JSON object for this call */
    struct ast_json *call_root = ast_json_object_create();
    /* Array to store cycle updates */
    struct ast_json *cycle_array = ast_json_array_create();
    /* Attach array under linkedid key */
    ast_json_object_set(call_root, linkedid, cycle_array);

    ast_log(LOG_NOTICE, "[WalkieTalkie] Tracking new call JSON for linkedid=%s\n", linkedid);


    while (!ast_check_hangup(chan)) {

        loop_count++;

        struct ast_frame *f = ast_read(chan);
        if (!f) break;

        if (f->frametype == AST_FRAME_CONTROL &&
            f->subclass.integer == AST_CONTROL_HANGUP) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Caller hung up\n");
            ast_frfree(f);
            goto caller_cleanup;
        }
        ast_frfree(f);

        if (ast_channel_state(chan) != AST_STATE_UP) {
            if (ast_answer(chan)) {
                ast_log(LOG_WARNING, "[WalkieTalkie] Failed to answer channel\n");
                break;
            }
        }

        /* Create fresh JSON for this loop */
        struct ast_json *cycle_obj = ast_json_object_create();
        if (!cycle_obj) {
            ast_log(LOG_WARNING, "[WalkieTalkie] Failed to create JSON object\n");
            continue;
        }

        /* Determine caller position and announcement behavior */
        int position = get_caller_position(c, mc->chan);
        ast_log(LOG_NOTICE, "[WalkieTalkie] Caller position=%d, announcement=%d\n", position, c->announcement);

        /* Declare dialstatus here — outside loops */
        const char *dialstatus = NULL;

        /* Control whether to dial or not */
        int should_dial = 0;

        if (c->announcement == 0) {
        /* Announcement disabled: always dial */
        should_dial = 1;
        ast_log(LOG_NOTICE, "[WalkieTalkie] Announcement=NO → Proceeding to Dial()\n");
        } else if (c->announcement == 1 && position == 1) {
            /* Announcement enabled: only first caller dials */
            should_dial = 1;
            ast_log(LOG_NOTICE, "[WalkieTalkie] Announcement=YES and position=1 → Proceeding to Dial()\n");
        } else {
            /* Announcement enabled and not first caller → hold on MOH */
            should_dial = 0;
            ast_log(LOG_NOTICE, "[WalkieTalkie] Announcement=YES and position=%d → MOH only (skip Dial)\n", position);
        }

        /* Skip Dial for non-first callers when announcement=YES */
        if (!should_dial) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Skipping Dial: playing MOH for %d sec before announcement...\n", c->moh_length);

            /* Step 1: Start MOH */
            ast_moh_start(chan, c->mohclass, NULL);

            /* Step 2: Sleep for full MOH length (in milliseconds) */
            int moh_ms = c->moh_length * 1000;
            ast_safe_sleep(chan, moh_ms);

            /* Step 3: Stop MOH before playing announcement */
            ast_moh_stop(chan);

            /* Step 4: Get caller’s position and estimated hold time */
            int estimate = get_estimated_hold_time(c, mc);
            int position = get_caller_position(c, mc->chan);


            /* If first in queue, only play once */
            if (position == 1) {
                if (mc->first_announcement_played == 0) {
                ast_log(LOG_NOTICE, "[WalkieTalkie] position=1 (you are next) → playing announcement once only\n");
                play_announcement(chan, c, mohclass, estimate, position);
                mc->first_announcement_played = 1;
                } else {
                    ast_log(LOG_NOTICE, "[WalkieTalkie] position=1 announcement already played, skipping\n");
                }
            } else {
                play_announcement(chan, c, mohclass, estimate, position);
            }
            /* Step 6: Loop back after short delay */
            ast_safe_sleep(chan, 1000);
            continue; /* Go to next iteration of while() */
        }


        /* --------------------------
           Sticky Agent Logic
           -------------------------- */
        const char *sticky_agents = pbx_builtin_getvar_helper(chan, "STICKY_AGENT_LIST");
        const char *sticky_done   = pbx_builtin_getvar_helper(chan, "STICKY_AGENT_DONE");

        if (sticky_agents && strlen(sticky_agents) > 0) {

            /* Skip if already done */
        if (sticky_done && !strcasecmp(sticky_done, "1")) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] STICKY_AGENT_DONE=1 → skipping sticky retry\n");
            goto after_sticky;
        }

        ast_log(LOG_NOTICE, "[WalkieTalkie] STICKY_AGENT_LIST found: %s\n", sticky_agents);

        /* Normalize list */
        char sticky_clean[1024];
        snprintf(sticky_clean, sizeof(sticky_clean), "%s", sticky_agents);
        for (char *p = sticky_clean; *p; ++p) {
            if (*p == '[' || *p == ']' || *p == '{' || *p == '}' || *p == '\'' || *p == ' ')
                *p = ',';
        }

        char compact[1024] = "";
        char *dst = compact;
        for (char *src = sticky_clean; *src; ++src) {
            if (*src == ',' && (dst == compact || *(dst - 1) == ',')) continue;
                *dst++ = *src;
            }
        *dst = '\0';
        while (compact[0] == ',') memmove(compact, compact + 1, strlen(compact));
            size_t len = strlen(compact);
        while (len > 0 && compact[len - 1] == ',') compact[--len] = '\0';

             ast_log(LOG_NOTICE, "[WalkieTalkie] Normalized sticky list: %s\n", compact);

        /* Mark as done immediately */
        pbx_builtin_setvar_helper(chan, "STICKY_AGENT_DONE", "1");

        /* Dial each sticky agent one by one */
        char *saveptr = NULL;
        char *token = strtok_r(compact, ",", &saveptr);
        int sticky_answered = 0;

        struct ast_json *sticky_obj = ast_json_object_create();

        while (token) {
            ast_trim_blanks(token);
            if (!strlen(token)) {
                token = strtok_r(NULL, ",", &saveptr);
                continue;
            }

            ast_log(LOG_NOTICE, "[WalkieTalkie] Trying sticky agent: %s\n", token);
            char dialarg[256];
            snprintf(dialarg, sizeof(dialarg), "%s,%d,tTm", token, c->moh_length);
            pbx_exec(chan, pbx_findapp("Dial"), dialarg);


	    const char *dialstatus = pbx_builtin_getvar_helper(chan, "DIALSTATUS");
            ast_log(LOG_NOTICE, "[WalkieTalkie] Sticky agent %s DIALSTATUS=%s\n", token, dialstatus ? dialstatus : "UNKNOWN");


            /* Record individual agent status inside sticky-agent subobject */
            ast_json_object_set(sticky_obj, token, ast_json_string_create(dialstatus ? dialstatus : "UNKNOWN"));

            if (dialstatus && !strcasecmp(dialstatus, "ANSWER")) {
                sticky_answered = 1;
                ast_json_object_set(cycle_obj, "StickyAgent", sticky_obj);
                ast_log(LOG_NOTICE, "[WalkieTalkie] Sticky agent answered → cleanup\n");
                memberstatus_append_cycle(c, cycle_obj);
                ast_json_array_append(cycle_array, ast_json_ref(cycle_obj));
                ast_json_unref(cycle_obj);
                goto caller_cleanup;
            }

            if (ast_check_hangup(chan)) {
                ast_log(LOG_NOTICE, "[WalkieTalkie] Channel hung up during sticky dial\n");
                ast_json_unref(cycle_obj);
                ast_json_unref(sticky_obj);
                goto caller_cleanup;
            }

            token = strtok_r(NULL, ",", &saveptr);
        }

        if (!sticky_answered) {
            ast_json_object_set(cycle_obj, "StickyAgent", sticky_obj);
            ast_log(LOG_NOTICE, "[WalkieTalkie] All sticky agents failed — No Answer\n");
        }else {
            ast_json_unref(sticky_obj);
        }

        } else {
            ast_log(LOG_NOTICE, "[WalkieTalkie] STICKY_AGENT_LIST empty → skipping sticky logic\n");
        }


        after_sticky:

        // --------------------------
        // Check if caller already hung up after sticky agents
        // --------------------------
        if (ast_check_hangup(chan)) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Caller disconnected after sticky agents, skipping ringall\n");
            ast_json_unref(cycle_obj);
            goto caller_cleanup;
        }

        /* --------------------------
           Ringall members
           -------------------------- */
        char ringall_dial[1024] = "";
        AST_LIST_TRAVERSE(&c->members, m, entry) {
            if (ast_check_hangup(chan)) {
                ast_log(LOG_NOTICE, "[WalkieTalkie] Hangup detected mid-loop, stopping\n");
                goto caller_cleanup;
            }
            if (m && m->strategy && !strcasecmp(m->strategy, "ringall")) {
                if (strlen(ringall_dial) > 0)
                    strncat(ringall_dial, "&", sizeof(ringall_dial) - strlen(ringall_dial) - 1);
                strncat(ringall_dial, m->name, sizeof(ringall_dial) - strlen(ringall_dial) - 1);
                }
            }

        const char *ringall_status = NULL;
        if (strlen(ringall_dial) > 0) {
            char dialarg[1100];
            snprintf(dialarg, sizeof(dialarg), "%s,%d,tTm", ringall_dial, c->moh_length);
            pbx_exec(chan, pbx_findapp("Dial"), dialarg);

        ringall_status = pbx_builtin_getvar_helper(chan, "DIALSTATUS");
        if (ringall_status && *ringall_status)
            ast_json_object_set(cycle_obj, "Ringall", ast_json_string_create(ringall_status));

        AST_LIST_TRAVERSE(&c->members, m, entry) {
            if (m && !strcasecmp(m->strategy, "ringall")) {
                ast_free(m->status);
                m->status = ast_strdup(ringall_status ? ringall_status : "UNKNOWN");
            }
        }

        if (ringall_status && !strcasecmp(ringall_status, "ANSWER")) {
            is_bridge = 1;
            AST_LIST_TRAVERSE(&c->members, m, entry) {
                if (m && strstr(dialarg, m->name)) {
                    answering_member = m;
                    break;
                }
            }
            memberstatus_append_cycle(c, cycle_obj);
            ast_json_array_append(cycle_array, ast_json_ref(cycle_obj));
            ast_json_unref(cycle_obj);
            ast_log(LOG_NOTICE, "[WalkieTalkie] Ringall answered\n");
             goto caller_cleanup;
        }

       /* Capture this for later */
        dialstatus = ringall_status;
        if (ast_check_hangup(chan)) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Channel hung up after Dial (ringall)\n");
            ast_json_unref(cycle_obj);
            goto caller_cleanup;
        }
    }

    /* --------------------------
       Linear members
       -------------------------- */
    AST_LIST_TRAVERSE(&c->members, m, entry) {
        if (ast_check_hangup(chan)) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Hangup detected mid-loop, stopping\n");
            goto caller_cleanup;
        }
        if (m && m->strategy && !strcasecmp(m->strategy, "linear")) {
               if (ast_check_hangup(chan)) {
                   ast_log(LOG_NOTICE, "[WalkieTalkie] Channel hung up before Dial (linear)\n");
                   ast_json_unref(cycle_obj);
                   goto caller_cleanup;
               }
            char dialarg[256];
            snprintf(dialarg, sizeof(dialarg), "%s,%d,tTm", m->name, c->moh_length);
            pbx_exec(chan, pbx_findapp("Dial"), dialarg);

            if (ast_check_hangup(chan)) {
                ast_log(LOG_NOTICE, "[WalkieTalkie] Hangup detected mid-loop, stopping\n");
                memberstatus_append_cycle(c, cycle_obj);
                ast_json_array_append(cycle_array, ast_json_ref(cycle_obj));
                ast_json_unref(cycle_obj);
                ast_log(LOG_NOTICE, "[WalkieTalkie] Call answered by %s\n", m->name);
                goto caller_cleanup;
            }

            const char *dialstatus = pbx_builtin_getvar_helper(chan, "DIALSTATUS");
            if (dialstatus && *dialstatus) {
                ast_free(m->status);
                m->status = ast_strdup(dialstatus);
                ast_log(LOG_NOTICE, "[MYAPP] Member %s DIALSTATUS = %s\n", m->name, dialstatus);
                if (strcasecmp(dialstatus, "IDLE") != 0)
                    ast_json_object_set(cycle_obj, m->name, ast_json_string_create(dialstatus));
            }

            if (dialstatus && !strcasecmp(dialstatus, "ANSWER")) {
                is_bridge = 1;
                answering_member = m;
                memberstatus_append_cycle(c, cycle_obj);
                ast_json_array_append(cycle_array, ast_json_ref(cycle_obj));
                ast_json_unref(cycle_obj);
                ast_log(LOG_NOTICE, "[WalkieTalkie] Call answered by %s\n", m->name);
                goto caller_cleanup;
            }
        }
    }

    /* Add default NOANSWER if nothing was set this round */
    if (ast_json_object_size(cycle_obj) == 0) {
        ast_json_object_set(cycle_obj, "Ringall", ast_json_string_create("NOANSWER"));
    }

    /* Append and release this cycle JSON */
    ast_log(LOG_NOTICE, "[MYAPP] Appending member status JSON cycle...\n");
    memberstatus_append_cycle(c, cycle_obj);
    if (cycle_array && ast_json_typeof(cycle_array) == AST_JSON_ARRAY)
        ast_json_array_append(cycle_array, ast_json_ref(cycle_obj));
    ast_json_unref(cycle_obj);
    ast_log(LOG_NOTICE, "[MYAPP] JSON append done, sleeping 2s...\n");

    /* --------------------------
       Handle announcements after Dial
       -------------------------- */
    if (c->announcement == 1) {
        if ((dialstatus && !strcasecmp(dialstatus, "BUSY")) || (dialstatus && !strcasecmp(dialstatus, "CHANUNAVAIL"))) {
            ast_log(LOG_NOTICE, "[WalkieTalkie] Dialstatus=BUSY and CHANUNAVAIL→ Skipping announcement this round\n");
            ast_moh_start(chan, c->mohclass, NULL);
            ast_safe_sleep(chan, c->moh_length * 1000);
            ast_moh_stop(chan);
            int estimate = get_estimated_hold_time(c, mc);
            int position = get_caller_position(c, mc->chan);
            //mc->first_announcement_played = 1;
            if (mc->first_announcement_played == 0){
                mc->first_announcement_played = 1;
                play_announcement(chan, c, mohclass, estimate, position);
            }
            continue;
        } else {
            int estimate = get_estimated_hold_time(c, mc);
            int position = get_caller_position(c, mc->chan);
            if (mc->first_announcement_played == 0){
                mc->first_announcement_played = 1;
                play_announcement(chan, c, mohclass, estimate, position);
            }
        }
    } else {
        ast_log(LOG_NOTICE, "[WalkieTalkie] Announcement disabled; no playback this loop\n");
        goto caller_cleanup;
    }

    ast_safe_sleep(chan, 2000);
}
caller_cleanup:
    ast_mutex_lock(&c->lock);
    AST_LIST_REMOVE(&c->callers, mc, entry);
    ast_mutex_unlock(&c->lock);
    ast_free(mc);

    ast_moh_stop(chan);

    set_custom_dialstatus(chan, is_bridge);

    if (answering_member) {
        struct timeval end_time = ast_tvnow();
        double call_duration = ast_tvdiff_ms(end_time, mc->join_time) / 1000.0;

        ast_mutex_lock(&c->lock);
        c->average_call_duration =
            ((c->average_call_duration * c->total_answered_calls) + call_duration) /
            (c->total_answered_calls + 1);
        c->total_answered_calls++;
        ast_mutex_unlock(&c->lock);

        ast_log(LOG_NOTICE, "[WalkieTalkie] Updated average call duration: %.1f sec\n",
                c->average_call_duration);
    }

    if (answering_member) {
        ast_log(LOG_NOTICE, "[WalkieTalkie] Final answering member: %s\n", answering_member->name);
    } else {
        ast_log(LOG_NOTICE, "[WalkieTalkie] No member answered\n");
    }

    if (answering_member)
        pbx_builtin_setvar_helper(chan, "ANSWEREDMEMBER", answering_member->name);

    /* Set channel variable for dialplan/AGI */
    /* ✅ Dump and store final per-call JSON in CALLTRACES */
    char *final_json = ast_json_dump_string_format(call_root, AST_JSON_COMPACT);
    if (final_json) {
        pbx_builtin_setvar_helper(chan, "CALLTRACES", final_json);
        ast_log(LOG_NOTICE, " ^|^e [WalkieTalkie] Stored CALLTRACES for linkedid=%s: %s\n", linkedid, final_json);
        ast_json_free(final_json);
    } else {
        ast_log(LOG_WARNING, "[WalkieTalkie] Failed to generate final CALLTRACES JSON for linkedid=%s\n", linkedid);
    }

    /* Release JSON memory */
    ast_json_unref(call_root);
    /* ✅ Clean up JSON array after call completes */
    if (c->member_status_json_array) {
        ast_json_unref(c->member_status_json_array);
        c->member_status_json_array = NULL;
        ast_log(LOG_NOTICE, "[MYAPP] Cleared member_status_json_array after call completion\n");
    }

    ast_log(LOG_NOTICE, "[WalkieTalkie] Caller cleaned up, MOH stopped\n");
    return 0;
}

/* -------------------------------------------------
 * Dialplan entrypoint
 * ------------------------------------------------- */
static const char *load_announcement_from_realtime(const char *ctx_name)
{
    struct myapp_context *c = load_realtime_myapp(ctx_name);
    if (!c)
        return NULL;

    c->member_status_json_array = ast_json_array_create();
    if (!c->member_status_json_array) {
        ast_log(LOG_WARNING, "[MYAPP] Failed to create member_status_json_array\n");
        ast_free(c);
        return NULL;
    }

    const char *ann = (c->announcement) ? "yes" : "no";
    free_myapp_context(c); // free since we only needed announcement
    return ann;
}

static int myapp_exec(struct ast_channel *chan, const char *data)
{
    struct myapp_context *c = NULL;

    ast_verb(3, " ^=^t Ajay Thakur\n");
    ast_log(LOG_WARNING, " ^=^t Custom app by Ajay Thakur mail ID: ajay@walkover.in \n");

    if (ast_strlen_zero(data)) {
        ast_log(LOG_WARNING, "[WalkieTalkie] No context name provided!\n");
        return -1;
    }

    AST_RWLIST_RDLOCK(&contexts);
    AST_RWLIST_TRAVERSE(&contexts, c, entry) {
        if (!strcasecmp(c->name, data)) {
            AST_RWLIST_UNLOCK(&contexts);

            /* Refresh announcement from Realtime */
            const char *announcement_val = load_announcement_from_realtime(data);
            c->announcement = (announcement_val && !strcasecmp(announcement_val, "yes")) ? 1 : 0;

            return run_myapp_context(chan, c);
        }
    }
    AST_RWLIST_UNLOCK(&contexts);

    /* If not found, load entire context from Realtime */
    c = load_realtime_myapp(data);
    if (!c) {
        ast_log(LOG_WARNING, "[WalkieTalkie] Context '%s' not found\n", data);
        return -1;
    }

    AST_RWLIST_WRLOCK(&contexts);
    AST_RWLIST_INSERT_TAIL(&contexts, c, entry);
    AST_RWLIST_UNLOCK(&contexts);

    return run_myapp_context(chan, c);

    if (chan && ast_channel_state(chan) != AST_STATE_DOWN)
        return AST_PBX_SUCCESS;  // ✅ Continue dialplan
    else
        return AST_PBX_HANGUP;
}


/* ------------------------------
 * CLI Command: WalkieTalkie reload
 * ------------------------------ */
static char *cli_myapp_reload(struct ast_cli_entry *e, int cmd, struct ast_cli_args *a)
{
    switch (cmd) {
    case CLI_INIT:
        e->command = "WalkieTalkie reload";
        e->usage =
            "Usage: WalkieTalkie reload\n"
            "       Reloads the configuration file WalkieTalkie.conf\n";
        return NULL;
    case CLI_GENERATE:
        return NULL;
    }

    if (a->argc != 2) {
        return CLI_SHOWUSAGE;
    }

    if (load_config() == 0) {
        ast_cli(a->fd, "WalkieTalkie configuration reloaded successfully.\n");
    } else {
        ast_cli(a->fd, "WalkieTalkie reload failed, keeping previous configuration.\n");
    }

    return CLI_SUCCESS;
}


static struct ast_cli_entry cli_myapp[] = {
    AST_CLI_DEFINE(cli_myapp_reload, "Reload WalkieTalkie configuration"),
};

static int unload_module(void)
{
    struct myapp_context *c;

    /* Unregister CLI and applications */
    ast_cli_unregister_multiple(cli_myapp, ARRAY_LEN(cli_myapp));
    ast_unregister_application(app);              // Unregister main MyApp
    ast_unregister_application(app_add_member);   // Unregister AddMember app
    ast_unregister_application(app_remove_member);

ast_manager_unregister_hook(&walkietalkie_bridge_hook);
ast_log(LOG_NOTICE, "[WalkieTalkie] Unregistered AMI BridgeEnter hook.\n");

    AST_RWLIST_WRLOCK(&contexts);

    while ((c = AST_RWLIST_REMOVE_HEAD(&contexts, entry))) {
        struct myapp_member *m;
        while ((m = AST_LIST_REMOVE_HEAD(&c->members, entry))) {
            ast_free(m->name);
            ast_free(m->strategy);
            ast_free(m);
        }
        ast_free(c->name);
        ast_free(c);
    }

    AST_RWLIST_UNLOCK(&contexts);

    return 0;
}


static int load_module(void)
{
    load_config();  // load your WalkieTalkie.conf
    ast_cli_register_multiple(cli_myapp, ARRAY_LEN(cli_myapp));

    //stasis_subscribe_bridge_state_all(bridge_event_cb, NULL);

    // Register the dialplan application
    if (ast_register_application(app, myapp_exec, desc, NULL) != AST_MODULE_LOAD_SUCCESS) {
        ast_log(LOG_ERROR, "[WalkieTalkie] Failed to register application!\n");
        return AST_MODULE_LOAD_FAILURE;
    }

    if (ast_register_application(app_add_member, myapp_add_member_exec, desc_add_member, NULL) != AST_MODULE_LOAD_SUCCESS) {
        ast_log(LOG_ERROR, "[WalkieTalkie] Failed to register AppAddMember application!\n");
    }
    if (ast_register_application(app_remove_member, myapp_remove_member_exec, desc_remove_member, NULL) != AST_MODULE_LOAD_SUCCESS) {
        ast_log(LOG_ERROR, "[WalkieTalkie] Failed to register RemoveMember application!\n");
    }

ast_manager_register_hook(&walkietalkie_bridge_hook);
ast_log(LOG_NOTICE, "[WalkieTalkie] Registered AMI BridgeEnter hook (Asterisk 18).\n");

    return AST_MODULE_LOAD_SUCCESS;
}

//AST_MODULE_EXPORT_SYMBOL(walkietalkie_update_positions_on_bridge);
AST_MODULE_INFO_STANDARD(ASTERISK_GPL_KEY, "This Custom Application for Walkover Web Solution PVT LTD by Ajay Thakur mailID: ajay@walkover.in");
