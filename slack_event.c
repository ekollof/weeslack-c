#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>
#include <time.h>
#include <assert.h>

#include "weeslack.h"
#include "slack_event.h"
#include "slack_data.h"
#include "slack_buffer.h"
#include "slack_http.h"
#include "slack_ws.h"
#include "slack_cache.h"

static char *slack_event_render_formatting(const char *text);
static char *slack_event_format_files(struct json_object *msg_json);
static char *slack_event_format_attachments(struct json_object *msg_json);
static char *slack_event_apply_emoji_mode(struct t_weeslack_workspace *workspace,
                                          const char *text);
static char *slack_event_format_user(struct t_slack_user *user,
                                     const char *fallback_id,
                                     struct t_slack_channel *channel);
static void slack_event_emoji_cb(struct t_weeslack_workspace *workspace,
                                 int return_code, const char *output,
                                 void *user_data);
static void slack_event_presence_subscribe(struct t_weeslack_workspace *workspace);
static void slack_event_try_icat_preview(struct t_gui_buffer *buffer,
                                          const char *path,
                                          const char *mimetype);
static void slack_event_remember_self_upload(const char *file_id);
static int slack_event_is_recent_self_upload(const char *file_id);
static void slack_event_custom_emoji_icat(
    struct t_weeslack_workspace *workspace,
    struct t_gui_buffer *buffer,
    const char *text);
/* defined later in bootstrap chain */
void slack_event_fetch_emoji(struct t_weeslack_workspace *workspace);

/*
 * When processing history messages: 1 = also auto-download files + /icat
 * (focus / loadhistory). Background history leaves this 0.
 */
static int g_history_auto_download = 0;

/*
 * Live messages with remote files: first pass defers printing until downloads
 * finish; re-entry with this set prints + /icat under the [file] line.
 */
static int g_force_print_with_files = 0;

/*
 * When set, try_icat runs /icat immediately (timer / phase-2 context) so Kitty
 * places graphics under the just-printed [file] line. When clear, /icat is
 * deferred one tick (safe under nested Python / mid-handler). Only set around
 * a tight print+/icat loop — never across async waits.
 */
static int g_icat_immediate = 0;

/* Batch cache / API-flush paint job; gate may resume it after a prep batch. */
struct t_slack_hist_paint
{
    struct t_weeslack_workspace *workspace;
    struct t_slack_channel *channel;
    struct t_slack_history_ctx *ctx;
    struct json_object **msgs;
    int count;
    int index;
    int allow_downloads;
    char *req_latest;
    char *req_oldest;
    /* dig-older repaint: catch-up after full paint (no ctx). */
    int catchup_after;
    /*
     * 0 = "loaded N from cache"
     * 1 = "history N (sorted, deduped)"
     * 2 = "loaded N from history (pages…)" — API flush / catch-up
     */
    int footer_kind;
    int api_page;
    int api_truncated;
    /* 1 = set history_state=3 when this job finishes (API flush). */
    int finish_history_done;
};

/*
 * Pre-download gate: fetch files first, then print + /icat under each [file].
 *
 * Paths:
 *  - ctx: API history flush
 *  - live_msg + live_channel: live file-share defer
 *  - paint_msgs + paint_channel: one cache-seed / dig-older batch
 *
 * Kitty -print_immediately only places graphics at the current buffer end,
 * so bulk paths finish downloads for a batch before printing that batch.
 */
struct t_slack_hist_gate
{
    struct t_weeslack_workspace *workspace;
    struct t_slack_history_ctx *ctx;
    struct json_object *live_msg;
    struct t_slack_channel *live_channel;
    /* Cache seed / repaint (owned msgs when free_paint_msgs). */
    struct t_slack_channel *paint_channel;
    struct json_object **paint_msgs;
    int paint_count;
    int free_paint_msgs;
    char *paint_footer; /* optional line after paint (network prefix applied) */
    /* After cache-seed paint: fire conversations.history. */
    struct t_slack_history_ctx *continue_ctx;
    char *req_latest;
    char *req_oldest;
    /* After dig-older repaint: catch up messages newer than cache tip. */
    int catchup_after_paint;
    /* After this batch's phase-2: continue batched hist_paint (not freed). */
    struct t_slack_hist_paint *resume_paint;
    int remaining;
};

/* Opaque until full definition later in history section. */
struct t_slack_history_ctx;

static void slack_event_hist_gate_done_one(struct t_slack_hist_gate *gate);
static int slack_event_history_prep_message_files(
    struct t_weeslack_workspace *workspace,
    struct t_slack_channel *channel,
    struct json_object *msg_json,
    struct t_gui_buffer *buffer,
    struct t_slack_hist_gate *gate);
static void slack_event_hist_paint_free(struct t_slack_hist_paint *p);
static int slack_event_hist_paint_cb(const void *pointer, void *data,
                                     int remaining_calls);
static int slack_event_history_request(struct t_weeslack_workspace *workspace,
                                        struct t_slack_history_ctx *ctx,
                                        const char *cursor,
                                        const char *latest,
                                        const char *oldest);
static void slack_event_history_ctx_free(struct t_slack_history_ctx *ctx);
/* Defined with history fetch; used by dig-older repaint / RTM hello. */
void slack_event_fetch_history_catchup(struct t_weeslack_workspace *workspace,
                                        struct t_slack_channel *channel,
                                        int force);

/* ============================================================
 * Common error checking for Slack API responses
 * ============================================================ */

int
slack_api_check_error(struct t_weeslack_workspace *workspace,
                      struct json_object *json, const char *context)
{
    struct json_object *ok_obj;
    if (!json || !json_object_object_get_ex(json, "ok", &ok_obj) ||
        !json_object_get_boolean(ok_obj))
    {
        struct json_object *error_obj;
        const char *error_str = "unknown";
        if (json && json_object_object_get_ex(json, "error", &error_obj))
            error_str = slack_json_str(error_obj, "unknown");

        if (strcmp(error_str, "invalid_auth") == 0 ||
            strcmp(error_str, "token_revoked") == 0 ||
            strcmp(error_str, "token_expired") == 0)
        {
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: authentication failed (%s) — "
                            "token may be expired or revoked",
                            weechat_prefix("error"), error_str);
        }
        else if (strcmp(error_str, "ratelimited") == 0)
        {
            /* HTTP layer retries; this is a final failure after retries */
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: rate limited by Slack API (%s) "
                            "after retries",
                            weechat_prefix("error"), context);
        }
        else
        {
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: %s API error: %s",
                            weechat_prefix("error"), context, error_str);
        }
        return 1;
    }
    return 0;
}

/* ============================================================
 * Emoji replacement (common shortcodes → unicode)
 * ============================================================ */

struct slack_emoji_entry
{
    const char *name;
    const char *unicode;
};

/* Custom emoji from emoji.list (name → display replacement), per workspace */
struct t_slack_custom_emoji
{
    char *name;
    char *value; /* unicode, URL, or alias target */
    struct t_weeslack_workspace *workspace;
    struct t_slack_custom_emoji *next;
};

static struct t_slack_custom_emoji *slack_custom_emoji_list = NULL;

/*
 * Standard emoji from weemoji.json (wee-slack file in WeeChat data dir).
 * Separate from workspace custom emoji so emoji.list refresh does not wipe it.
 */
struct t_slack_weemoji
{
    char *name;
    char *unicode;
    struct t_slack_weemoji *next;
};

enum { SLACK_WEEMOJI_BUCKETS = 512 };
static_assert((SLACK_WEEMOJI_BUCKETS & (SLACK_WEEMOJI_BUCKETS - 1)) == 0,
              "weemoji bucket count must be a power of two");
static struct t_slack_weemoji *slack_weemoji_buckets[SLACK_WEEMOJI_BUCKETS];
static int slack_weemoji_count = 0;

static unsigned int
slack_weemoji_hash(const char *name)
{
    unsigned int h = 5381;
    unsigned char c;

    if (!name)
        return 0;
    while ((c = (unsigned char)*name++) != '\0')
        h = ((h << 5) + h) + c;
    return h % SLACK_WEEMOJI_BUCKETS;
}

static void
slack_weemoji_clear(void)
{
    int i;

    for (i = 0; i < SLACK_WEEMOJI_BUCKETS; i++)
    {
        struct t_slack_weemoji *e, *next;
        for (e = slack_weemoji_buckets[i]; e; e = next)
        {
            next = e->next;
            free(e->name);
            free(e->unicode);
            free(e);
        }
        slack_weemoji_buckets[i] = NULL;
    }
    slack_weemoji_count = 0;
}

static void
slack_weemoji_add(const char *name, const char *unicode)
{
    struct t_slack_weemoji *e;
    unsigned int b;

    if (!name || !name[0] || !unicode || !unicode[0])
        return;

    b = slack_weemoji_hash(name);
    for (e = slack_weemoji_buckets[b]; e; e = e->next)
    {
        if (strcmp(e->name, name) == 0)
        {
            free(e->unicode);
            e->unicode = strdup(unicode);
            return;
        }
    }

    e = calloc(1, sizeof(*e));
    if (!e)
        return;
    e->name = strdup(name);
    e->unicode = strdup(unicode);
    if (!e->name || !e->unicode)
    {
        free(e->name);
        free(e->unicode);
        free(e);
        return;
    }
    e->next = slack_weemoji_buckets[b];
    slack_weemoji_buckets[b] = e;
    slack_weemoji_count++;
}

static const char *
slack_weemoji_lookup(const char *name)
{
    struct t_slack_weemoji *e;

    if (!name || !name[0] || slack_weemoji_count <= 0)
        return NULL;
    for (e = slack_weemoji_buckets[slack_weemoji_hash(name)]; e; e = e->next)
    {
        if (strcmp(e->name, name) == 0)
            return e->unicode;
    }
    return NULL;
}

/*
 * Load weemoji.json like wee-slack:
 *   $weechat_data_dir/weemoji.json (or weechat_dir)
 *   else $weechat_sharedir/weemoji.json
 * Silent no-op if missing; keeps static fallback table.
 */
void
slack_event_load_weemoji(void)
{
    const char *data_dir;
    const char *share_dir;
    char path[1024];
    struct json_object *root = NULL;
    struct json_object *old_fmt;
    int path_ok = 0;

    slack_weemoji_clear();

    data_dir = weechat_info_get("weechat_data_dir", "");
    if (!data_dir || !data_dir[0])
        data_dir = weechat_info_get("weechat_dir", "");
    share_dir = weechat_info_get("weechat_sharedir", "");

    if (data_dir && data_dir[0])
    {
        snprintf(path, sizeof(path), "%s/weemoji.json", data_dir);
        if (access(path, R_OK) == 0)
            path_ok = 1;
    }
    if (!path_ok && share_dir && share_dir[0])
    {
        snprintf(path, sizeof(path), "%s/weemoji.json", share_dir);
        if (access(path, R_OK) == 0)
            path_ok = 1;
    }
    if (!path_ok)
        return;

    root = json_object_from_file(path);
    if (!root)
    {
        weechat_printf(NULL,
                       "%sweeslack: failed to parse weemoji.json (%s)",
                       weechat_prefix("error"), path);
        return;
    }

    /* Old wee-slack format was { "emoji": { ... } } */
    if (json_object_object_get_ex(root, "emoji", &old_fmt))
    {
        weechat_printf(NULL,
                       "%sweeslack: weemoji.json is an old format; update it "
                       "(expected name → {unicode, …} map)",
                       weechat_prefix("error"));
        json_object_put(root);
        return;
    }

    if (!json_object_is_type(root, json_type_object))
    {
        weechat_printf(NULL,
                       "%sweeslack: weemoji.json root is not an object",
                       weechat_prefix("error"));
        json_object_put(root);
        return;
    }

    {
        json_object_object_foreach(root, key, val)
        {
            struct json_object *uni_obj, *skins_obj;

            if (!json_object_is_type(val, json_type_object))
                continue;
            if (json_object_object_get_ex(val, "unicode", &uni_obj))
            {
                const char *uni = json_object_get_string(uni_obj);
                if (uni && uni[0])
                    slack_weemoji_add(key, uni);
            }
            if (json_object_object_get_ex(val, "skinVariations", &skins_obj) &&
                json_object_is_type(skins_obj, json_type_object))
            {
                json_object_object_foreach(skins_obj, sk_key, sk_val)
                {
                    struct json_object *sk_name, *sk_uni;
                    const char *sname = NULL, *suni = NULL;

                    (void)sk_key;
                    if (!json_object_is_type(sk_val, json_type_object))
                        continue;
                    if (json_object_object_get_ex(sk_val, "name", &sk_name))
                        sname = json_object_get_string(sk_name);
                    if (json_object_object_get_ex(sk_val, "unicode", &sk_uni))
                        suni = json_object_get_string(sk_uni);
                    if (sname && sname[0] && suni && suni[0])
                        slack_weemoji_add(sname, suni);
                }
            }
        }
    }

    weechat_printf(NULL,
                   "%sweeslack: loaded %d emoji from %s",
                   weechat_prefix("network"),
                   slack_weemoji_count, path);
    json_object_put(root);
}

void
slack_event_unload_weemoji(void)
{
    slack_weemoji_clear();
}

int
slack_event_weemoji_count(void)
{
    return slack_weemoji_count;
}

void
slack_event_weemoji_foreach(void (*cb)(const char *name, const char *unicode,
                                       void *data),
                            void *data)
{
    int i;

    if (!cb)
        return;
    for (i = 0; i < SLACK_WEEMOJI_BUCKETS; i++)
    {
        struct t_slack_weemoji *e;
        for (e = slack_weemoji_buckets[i]; e; e = e->next)
            cb(e->name, e->unicode, data);
    }
}

void
slack_event_custom_emoji_foreach(struct t_weeslack_workspace *workspace,
                                void (*cb)(const char *name, const char *value,
                                           void *data), void *data)
{
    struct t_slack_custom_emoji *emoji;
    if (!workspace || !cb)
        return;
    for (emoji = slack_custom_emoji_list; emoji; emoji = emoji->next)
        if (emoji->workspace == workspace)
            cb(emoji->name, emoji->value, data);
}

static void
slack_custom_emoji_clear_workspace(struct t_weeslack_workspace *workspace)
{
    struct t_slack_custom_emoji *e, *next, *prev = NULL;

    for (e = slack_custom_emoji_list; e; e = next)
    {
        next = e->next;
        if (workspace && e->workspace != workspace)
        {
            prev = e;
            continue;
        }
        if (prev)
            prev->next = next;
        else
            slack_custom_emoji_list = next;
        free(e->name);
        free(e->value);
        free(e);
    }
}

static void
slack_custom_emoji_add(struct t_weeslack_workspace *workspace,
                       const char *name, const char *value)
{
    struct t_slack_custom_emoji *e;

    if (!name || !name[0] || !value)
        return;

    e = calloc(1, sizeof(*e));
    if (!e)
        return;
    e->name = strdup(name);
    e->value = strdup(value);
    e->workspace = workspace;
    e->next = slack_custom_emoji_list;
    slack_custom_emoji_list = e;
}

/* Prefer workspace match; fall back to any team (aliases / single-team). */
static const char *
slack_custom_emoji_lookup(struct t_weeslack_workspace *workspace,
                          const char *name)
{
    struct t_slack_custom_emoji *e;
    const char *fallback = NULL;

    for (e = slack_custom_emoji_list; e; e = e->next)
    {
        if (strcmp(e->name, name) != 0)
            continue;
        if (workspace && e->workspace == workspace)
            return e->value;
        if (!fallback)
            fallback = e->value;
    }
    return fallback;
}

void
slack_event_free_workspace_data(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;
    slack_custom_emoji_clear_workspace(workspace);
    slack_user_free_workspace(workspace);
    slack_bot_free_workspace(workspace);
    slack_subteam_free_workspace(workspace);
}

static const struct slack_emoji_entry slack_emoji_common[] = {
    { "+1", "\xF0\x9F\x91\x8D" },         /* 👍 */
    { "-1", "\xF0\x9F\x91\x8E" },         /* 👎 */
    { "thumbsup", "\xF0\x9F\x91\x8D" },   /* 👍 */
    { "thumbsdown", "\xF0\x9F\x91\x8E" }, /* 👎 */
    { "heart", "\xE2\x9D\xA4" },           /* ❤ */
    { "smile", "\xF0\x9F\x98\x84" },       /* 😄 */
    { "laughing", "\xF0\x9F\x98\x82" },    /* 😂 */
    { "joy", "\xF0\x9F\x98\x82" },         /* 😂 */
    { "cry", "\xF0\x9F\x98\xA2" },         /* 😢 */
    { "angry", "\xF0\x9F\x98\xA0" },       /* 😠 */
    { "thumbsup", "\xF0\x9F\x91\x8D" },   /* 👍 */
    { "fire", "\xF0\x9F\x94\xA5" },        /* 🔥 */
    { "rocket", "\xF0\x9F\x9A\x80" },      /* 🚀 */
    { "eyes", "\xF0\x9F\x91\x80" },        /* 👀 */
    { "tada", "\xF0\x9F\x8E\x89" },        /* 🎉 */
    { "wave", "\xF0\x9F\x91\x8B" },        /* 👋 */
    { "clap", "\xF0\x9F\x91\x8F" },        /* 👏 */
    { "ok_hand", "\xF0\x9F\x91\x8C" },     /* 👌 */
    { "pray", "\xF0\x9F\x99\x8F" },        /* 🙏 */
    { "sparkles", "\xE2\x9C\xA8" },        /* ✨ */
    { "star", "\xE2\xAD\x90" },            /* ⭐ */
    { "white_check_mark", "\xE2\x9C\x85" }, /* ✅ */
    { "x", "\xE2\x9D\x8C" },               /* ❌ */
    { "warning", "\xE2\x9A\xA0" },          /* ⚠ */
    { "bulb", "\xF0\x9F\x92\xA1" },        /* 💡 */
    { "memo", "\xF0\x9F\x93\x9D" },        /* 📝 */
    { "bug", "\xF0\x9F\x90\x9B" },         /* 🐛 */
    { "lock", "\xF0\x9F\x94\x92" },        /* 🔒 */
    { "unlock", "\xF0\x9F\x94\x93" },      /* 🔓 */
    { "link", "\xF0\x9F\x97\x97" },        /* 🔗 */
    { "confused", "\xF0\x9F\x98\x95" },    /* 😕 */
    { "slightly_smiling_face", "\xF0\x9F\x99\x82" }, /* 🙂 */
    { "thinking_face", "\xF0\x9F\xA4\x94" }, /* 🤔 */
    { "eyes", "\xF0\x9F\x91\x80" },
    { "100", "\xF0\x9F\x92\xAF" },
    { "pray", "\xF0\x9F\x99\x8F" },
    { "raised_hands", "\xF0\x9F\x99\x8C" },
    { "sweat_smile", "\xF0\x9F\x98\x85" },
    { "grinning", "\xF0\x9F\x98\x80" },
    { "wink", "\xF0\x9F\x98\x89" },
    { "sob", "\xF0\x9F\x98\xAD" },
    { "boom", "\xF0\x9F\x92\xA5" },
    { "tada", "\xF0\x9F\x8E\x89" },
    { NULL, NULL }
};

char *
slack_event_replace_emoji(struct t_weeslack_workspace *workspace,
                          const char *text)
{
    if (!text)
        return strdup("");

    size_t len = strlen(text);
    /* unicode replacements can be multi-codepoint (ZWJ sequences) */
    char *result = malloc(len * 8 + 1);
    if (!result)
        return strdup(text);

    const char *src = text;
    char *dst = result;

    while (*src)
    {
        if (*src == ':')
        {
            const char *end = strchr(src + 1, ':');
            /* weemoji names up to ~54 chars; allow skin-tone compound forms */
            if (end && (end - src - 1) > 0 && (end - src - 1) < 64)
            {
                char shortcode[64];
                size_t sc_len = (size_t)(end - src - 1);
                const char *replacement = NULL;
                size_t i;
                int valid = 1;

                memcpy(shortcode, src + 1, sc_len);
                shortcode[sc_len] = '\0';

                /* wee-slack: [a-z0-9_+-]+ (also allow uppercase for safety) */
                for (i = 0; i < sc_len; i++)
                {
                    char c = shortcode[i];
                    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '_' || c == '+' ||
                          c == '-'))
                    {
                        valid = 0;
                        break;
                    }
                }

                if (valid)
                {
                    const char *custom = slack_custom_emoji_lookup(workspace, shortcode);
                    if (custom && custom[0])
                    {
                        /* alias:foo → resolve once; URLs stay as :name: for TUI */
                        if (strncmp(custom, "alias:", 6) == 0)
                        {
                            const char *a = slack_custom_emoji_lookup(workspace, custom + 6);
                            if (!a || !a[0])
                                a = slack_weemoji_lookup(custom + 6);
                            if (a && a[0] && strncmp(a, "http", 4) != 0)
                                custom = a;
                            else
                                custom = NULL;
                        }
                        if (custom && strncmp(custom, "http", 4) != 0)
                            replacement = custom;
                    }
                    if (!replacement)
                        replacement = slack_weemoji_lookup(shortcode);
                    if (!replacement)
                    {
                        const struct slack_emoji_entry *e;
                        for (e = slack_emoji_common; e->name; e++)
                        {
                            if (strcmp(e->name, shortcode) == 0)
                            {
                                replacement = e->unicode;
                                break;
                            }
                        }
                    }
                    if (replacement && replacement[0])
                    {
                        size_t u_len = strlen(replacement);
                        memcpy(dst, replacement, u_len);
                        dst += u_len;
                        src = end + 1;
                        goto next;
                    }
                }
            }
        }

        *dst++ = *src++;
        next:;
    }
    *dst = '\0';

    return result;
}

/* emoji_render_mode: 0=emoji unicode, 1=keep :shortcodes:, 2=strip colons to text */
static char *
slack_event_apply_emoji_mode(struct t_weeslack_workspace *workspace,
                             const char *text)
{
    int mode;

    if (!text)
        return strdup("");

    mode = weechat_config_integer(weeslack_config.emoji_render_mode);
    if (mode == 1)
        return strdup(text);
    if (mode == 2)
    {
        /* :smile: → smile */
        size_t len = strlen(text);
        char *result = malloc(len + 1);
        const char *src = text;
        char *dst;

        if (!result)
            return strdup(text);
        dst = result;
        while (*src)
        {
            if (*src == ':')
            {
                const char *end = strchr(src + 1, ':');
                if (end && end > src + 1 && (end - src) < 34)
                {
                    size_t n = (size_t)(end - src - 1);
                    memcpy(dst, src + 1, n);
                    dst += n;
                    src = end + 1;
                    continue;
                }
            }
            *dst++ = *src++;
        }
        *dst = '\0';
        return result;
    }

    return slack_event_replace_emoji(workspace, text);
}

static char *
slack_event_format_user(struct t_slack_user *user, const char *fallback_id,
                        struct t_slack_channel *channel)
{
    const char *name = "unknown";
    const char *color = "default";
    const char *ext = "";
    char hex_color[16];
    struct t_slack_bot *bot = NULL;
    int is_private = 0;
    int colorize = 1;
    int use_full;

    if (channel &&
        (channel->type == SLACK_CHANNEL_TYPE_DM ||
         channel->type == SLACK_CHANNEL_TYPE_MPDM))
        is_private = 1;

    if (is_private &&
        !weechat_config_boolean(weeslack_config.colorize_private_chats))
        colorize = 0;

    use_full = weechat_config_boolean(weeslack_config.use_full_names);

    if (user)
    {
        if (use_full && user->real_name && user->real_name[0])
            name = user->real_name;
        else if (user->display_name && user->display_name[0])
            name = user->display_name;
        else if (user->real_name && user->real_name[0])
            name = user->real_name;
        else if (user->name && user->name[0])
            name = user->name;
        if (user->is_external)
        {
            ext = weechat_config_string(weeslack_config.external_user_suffix);
            if (!ext)
                ext = "";
        }
        if (colorize)
        {
            color = slack_user_get_color(user);
            if (color && color[0] && color[0] != '|' &&
                strspn(color, "0123456789abcdefABCDEF") == strlen(color) &&
                (strlen(color) == 6 || strlen(color) == 3))
            {
                snprintf(hex_color, sizeof(hex_color), "|#%s", color);
                color = hex_color;
            }
        }
    }
    else if (fallback_id && fallback_id[0])
    {
        bot = slack_bot_search(fallback_id);
        if (bot)
            name = slack_bot_best_name(bot);
        else
            name = fallback_id;
    }

    char buf[320];
    snprintf(buf, sizeof(buf), "%s%s%s%s",
             weechat_color(color),
             name,
             ext,
             weechat_color("reset"));
    return strdup(buf);
}

/* Pull plain text out of Block Kit (section / rich_text) when "text" is empty. */
static void
slack_blocks_collect_text(struct json_object *node, char *out, size_t out_size,
                          size_t *pos)
{
    enum json_type t;
    size_t i, n;

    if (!node || !out || !pos || *pos + 1 >= out_size)
        return;

    t = json_object_get_type(node);
    if (t == json_type_object)
    {
        struct json_object *text_obj, *elements, *type_obj;
        const char *type = NULL;

        if (json_object_object_get_ex(node, "type", &type_obj))
            type = json_object_get_string(type_obj);

        /* section / header / button style: { "text": { "text": "..." } }
         * or plain { "text": "..." } */
        if (json_object_object_get_ex(node, "text", &text_obj))
        {
            if (json_object_is_type(text_obj, json_type_string))
            {
                const char *s = json_object_get_string(text_obj);
                if (s && s[0] && *pos + 1 < out_size)
                {
                    int w = snprintf(out + *pos, out_size - *pos, "%s%s",
                                     *pos ? " " : "", s);
                    if (w > 0)
                        *pos += (size_t)w < out_size - *pos
                            ? (size_t)w : out_size - *pos - 1;
                }
            }
            else if (json_object_is_type(text_obj, json_type_object))
                slack_blocks_collect_text(text_obj, out, out_size, pos);
        }

        if (json_object_object_get_ex(node, "elements", &elements) &&
            json_object_is_type(elements, json_type_array))
        {
            n = (size_t)json_object_array_length(elements);
            for (i = 0; i < n; i++)
                slack_blocks_collect_text(
                    json_object_array_get_idx(elements, i),
                    out, out_size, pos);
        }

        /* rich_text_section leaves often have "text" string already handled */
        (void) type;
    }
    else if (t == json_type_array)
    {
        n = (size_t)json_object_array_length(node);
        for (i = 0; i < n; i++)
            slack_blocks_collect_text(json_object_array_get_idx(node, i),
                                      out, out_size, pos);
    }
}

/* Decode common Slack/HTML entities in message text (malloc; caller frees). */
static char *
slack_event_unescape_html(const char *text)
{
    size_t len, cap, pos = 0;
    char *out;
    const char *src;

    if (!text)
        return strdup("");
    len = strlen(text);
    /* numeric entities can expand to multi-byte UTF-8 */
    cap = len * 4 + 1;
    out = malloc(cap);
    if (!out)
        return strdup(text);

    for (src = text; *src && pos + 4 < cap; )
    {
        if (src[0] == '&')
        {
            if (strncmp(src, "&amp;", 5) == 0)
            { out[pos++] = '&'; src += 5; continue; }
            if (strncmp(src, "&lt;", 4) == 0)
            { out[pos++] = '<'; src += 4; continue; }
            if (strncmp(src, "&gt;", 4) == 0)
            { out[pos++] = '>'; src += 4; continue; }
            if (strncmp(src, "&quot;", 6) == 0)
            { out[pos++] = '"'; src += 6; continue; }
            if (strncmp(src, "&#39;", 5) == 0)
            { out[pos++] = '\''; src += 5; continue; }
            if (strncmp(src, "&apos;", 6) == 0)
            { out[pos++] = '\''; src += 6; continue; }
            /* numeric &#NNN; or &#xHH; */
            if (src[1] == '#' && src[2])
            {
                char *end = NULL;
                unsigned long cp;
                if (src[2] == 'x' || src[2] == 'X')
                    cp = strtoul(src + 3, &end, 16);
                else
                    cp = strtoul(src + 2, &end, 10);
                if (end && *end == ';' && cp > 0 && cp < 0x110000)
                {
                    if (cp < 0x80)
                        out[pos++] = (char)cp;
                    else if (cp < 0x800)
                    {
                        out[pos++] = (char)(0xC0 | (cp >> 6));
                        out[pos++] = (char)(0x80 | (cp & 0x3F));
                    }
                    else if (cp < 0x10000)
                    {
                        out[pos++] = (char)(0xE0 | (cp >> 12));
                        out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[pos++] = (char)(0x80 | (cp & 0x3F));
                    }
                    else
                    {
                        out[pos++] = (char)(0xF0 | (cp >> 18));
                        out[pos++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                        out[pos++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                        out[pos++] = (char)(0x80 | (cp & 0x3F));
                    }
                    src = end + 1;
                    continue;
                }
            }
        }
        out[pos++] = *src++;
    }
    out[pos] = '\0';
    return out;
}

static void
slack_reaction_build_piece(char *piece, size_t piece_sz,
                           const char *rname, int rcount,
                           char **users, int users_count)
{
    int show_nicks = weechat_config_boolean(weeslack_config.show_reaction_nicks);

    if (show_nicks && users && users_count > 0)
    {
        char nicks[384];
        size_t np = 0;
        int j;

        nicks[0] = '\0';
        for (j = 0; j < users_count && np + 48 < sizeof(nicks); j++)
        {
            struct t_slack_user *u = users[j] ? slack_user_search(users[j])
                                              : NULL;
            const char *nn = u ? slack_user_best_name(u)
                : (users[j] ? users[j] : "?");
            int n = snprintf(nicks + np, sizeof(nicks) - np, "%s%s",
                             np ? ", " : "", nn);
            if (n > 0)
                np += (size_t)n < sizeof(nicks) - np ? (size_t)n : 0;
        }
        if (users_count < rcount && np + 16 < sizeof(nicks))
            snprintf(nicks + np, sizeof(nicks) - np, "%s%s",
                     np ? ", " : "", "and others");
        snprintf(piece, piece_sz, ":%s:(%s)", rname, nicks);
    }
    else
        snprintf(piece, piece_sz, ":%s:%d", rname, rcount);
}

/*
 * Format reactions: " [:name:2 :heart:1]" or with nicks when configured.
 * Own reactions use color_reaction_suffix_added_by_you. Caller frees.
 */
static char *
slack_event_format_reactions(struct t_weeslack_workspace *workspace,
                             struct json_object *msg_json)
{
    struct json_object *reactions_obj;
    size_t cap = 768;
    char *out;
    size_t pos = 0;
    int i, count, any = 0;
    const char *my_id;
    const char *base_col, *mine_col;

    if (!msg_json ||
        !json_object_object_get_ex(msg_json, "reactions", &reactions_obj) ||
        !json_object_is_type(reactions_obj, json_type_array))
        return NULL;

    count = json_object_array_length(reactions_obj);
    if (count <= 0)
        return NULL;

    out = malloc(cap);
    if (!out)
        return NULL;
    out[0] = '\0';

    my_id = (workspace && workspace->my_user_id) ? workspace->my_user_id : NULL;
    base_col = weechat_config_string(weeslack_config.color_reaction_suffix);
    if (!base_col || !base_col[0])
        base_col = "darkgray";
    mine_col = weechat_config_string(
        weeslack_config.color_reaction_suffix_added_by_you);
    if (!mine_col || !mine_col[0])
        mine_col = "lightgreen";

    pos += (size_t)snprintf(out + pos, cap - pos, " %s[",
                            weechat_color(base_col));

    for (i = 0; i < count; i++)
    {
        struct json_object *r = json_object_array_get_idx(reactions_obj, i);
        struct json_object *name_obj, *count_obj, *users_obj;
        const char *rname = NULL;
        int rcount = 0, mine = 0, un = 0, j, written;
        char *uids_stack[32];
        char **uids = NULL;
        char piece[512];

        if (!r)
            continue;
        if (json_object_object_get_ex(r, "name", &name_obj))
            rname = json_object_get_string(name_obj);
        if (json_object_object_get_ex(r, "count", &count_obj))
            rcount = json_object_get_int(count_obj);
        if (!rname || rcount <= 0)
            continue;

        if (json_object_object_get_ex(r, "users", &users_obj) &&
            json_object_is_type(users_obj, json_type_array))
        {
            un = json_object_array_length(users_obj);
            if (un > 32)
                un = 32;
            uids = uids_stack;
            for (j = 0; j < un; j++)
            {
                struct json_object *u = json_object_array_get_idx(users_obj, j);
                const char *uid = json_object_get_string(u);
                uids[j] = (char *)uid;
                if (my_id && uid && strcmp(uid, my_id) == 0)
                    mine = 1;
            }
        }

        slack_reaction_build_piece(piece, sizeof(piece), rname, rcount,
                                   uids, un);

        if (pos + strlen(piece) + 48 >= cap)
        {
            char *n = realloc(out, cap * 2);
            if (!n)
                break;
            out = n;
            cap *= 2;
        }

        if (mine)
            written = snprintf(out + pos, cap - pos, "%s%s%s%s",
                               any ? " " : "",
                               weechat_color(mine_col), piece,
                               weechat_color(base_col));
        else
            written = snprintf(out + pos, cap - pos, "%s%s",
                               any ? " " : "", piece);
        if (written > 0)
            pos += (size_t)written < cap - pos ? (size_t)written : 0;
        any = 1;
    }

    if (!any)
    {
        free(out);
        return NULL;
    }
    if (pos + 8 < cap)
        snprintf(out + pos, cap - pos, "]%s", weechat_color("reset"));
    return out;
}

/* Reactions from the in-memory message model (RTM add/remove). Caller frees. */
static char *
slack_event_format_reactions_msg(struct t_weeslack_workspace *workspace,
                                  struct t_slack_message *msg)
{
    SlackReaction *r;
    size_t cap = 768;
    char *out;
    size_t pos = 0;
    int any = 0;
    const char *my_id;
    const char *base_col, *mine_col;

    if (!msg || !msg->reactions)
        return NULL;

    out = malloc(cap);
    if (!out)
        return NULL;
    out[0] = '\0';
    my_id = (workspace && workspace->my_user_id) ? workspace->my_user_id : NULL;
    base_col = weechat_config_string(weeslack_config.color_reaction_suffix);
    if (!base_col || !base_col[0])
        base_col = "darkgray";
    mine_col = weechat_config_string(
        weeslack_config.color_reaction_suffix_added_by_you);
    if (!mine_col || !mine_col[0])
        mine_col = "lightgreen";

    pos += (size_t)snprintf(out + pos, cap - pos, " %s[",
                            weechat_color(base_col));

    for (r = msg->reactions; r; r = r->next)
    {
        int mine = 0, j, written;
        char piece[512];

        if (!r->name || r->users_count <= 0)
            continue;
        if (my_id)
        {
            for (j = 0; j < r->users_count; j++)
            {
                if (r->users[j] && strcmp(r->users[j], my_id) == 0)
                {
                    mine = 1;
                    break;
                }
            }
        }
        slack_reaction_build_piece(piece, sizeof(piece), r->name,
                                   r->users_count, r->users, r->users_count);

        if (pos + strlen(piece) + 48 >= cap)
        {
            char *n = realloc(out, cap * 2);
            if (!n)
                break;
            out = n;
            cap *= 2;
        }
        if (mine)
            written = snprintf(out + pos, cap - pos, "%s%s%s%s",
                               any ? " " : "",
                               weechat_color(mine_col), piece,
                               weechat_color(base_col));
        else
            written = snprintf(out + pos, cap - pos, "%s%s",
                               any ? " " : "", piece);
        if (written > 0)
            pos += (size_t)written < cap - pos ? (size_t)written : 0;
        any = 1;
    }

    if (!any)
    {
        free(out);
        return NULL;
    }
    if (pos + 8 < cap)
        snprintf(out + pos, cap - pos, "]%s", weechat_color("reset"));
    return out;
}

/*
 * Build message-column text and hdata_update the buffer line for msg->ts.
 * Returns 1 if a line was rewritten.
 */
static int
slack_event_rewrite_message_line(struct t_weeslack_workspace *workspace,
                                  struct t_slack_channel *channel,
                                  struct t_slack_message *msg)
{
    char *formatted_text = NULL;
    char *emoji_text = NULL;
    char *formatted = NULL;
    char *reactions = NULL;
    char *body = NULL;
    size_t body_len;
    int ok = 0;
    const char *edit_color, *del_color;

    if (!channel || !channel->buffer || !msg)
        return 0;

    if (msg->is_deleted)
    {
        del_color = weechat_config_string(weeslack_config.color_deleted);
        if (!del_color || !del_color[0])
            del_color = "red";
        body_len = 64;
        body = malloc(body_len);
        if (!body)
            return 0;
        snprintf(body, body_len, "%s(deleted)%s",
                 weechat_color(del_color), weechat_color("reset"));
        ok = slack_buffer_modify_line(channel->buffer, msg->ts, body);
        free(body);
        return ok;
    }

    formatted_text = slack_event_render_formatting(msg->text ? msg->text : "");
    emoji_text = slack_event_apply_emoji_mode(
        workspace,
        formatted_text ? formatted_text : (msg->text ? msg->text : ""));
    formatted = slack_event_format_mentions(
        workspace, emoji_text ? emoji_text : "", channel);
    reactions = slack_event_format_reactions_msg(workspace, msg);

    body_len = (formatted ? strlen(formatted) : 0) +
               (reactions ? strlen(reactions) : 0) + 64;
    body = malloc(body_len);
    if (!body)
        goto out;

    if (msg->is_edited)
    {
        edit_color = weechat_config_string(weeslack_config.color_edited_suffix);
        if (!edit_color || !edit_color[0])
            edit_color = "yellow";
        snprintf(body, body_len, "%s%s %s(edited)%s",
                 formatted ? formatted : "",
                 reactions ? reactions : "",
                 weechat_color(edit_color),
                 weechat_color("reset"));
    }
    else
    {
        snprintf(body, body_len, "%s%s",
                 formatted ? formatted : "",
                 reactions ? reactions : "");
    }

    ok = slack_buffer_modify_line(channel->buffer, msg->ts, body);

out:
    free(formatted_text);
    free(emoji_text);
    free(formatted);
    free(reactions);
    free(body);
    return ok;
}

/* 1 if text mentions this user (personal highlight). */
static int
slack_event_text_mentions_me(struct t_weeslack_workspace *workspace,
                              const char *text)
{
    char needle[80];
    struct t_slack_user *me;
    const char *dn;

    if (!workspace || !workspace->my_user_id || !text || !text[0])
        return 0;
    snprintf(needle, sizeof(needle), "<@%s", workspace->my_user_id);
    if (strstr(text, needle) != NULL)
        return 1;
    me = slack_user_search(workspace->my_user_id);
    dn = me ? slack_user_best_name(me) : NULL;
    if (dn && dn[0])
    {
        char at[128];
        snprintf(at, sizeof(at), "@%s", dn);
        if (strstr(text, at) != NULL)
            return 1;
    }
    return 0;
}

/* Channel-wide: @channel / @here / @everyone */
static int
slack_event_text_channel_highlight(const char *text)
{
    if (!text)
        return 0;
    if (strstr(text, "<!channel>") || strstr(text, "<!here>") ||
        strstr(text, "<!everyone>"))
        return 1;
    return 0;
}

/* <!subteam^S…> only if we are a member of that usergroup */
static int
slack_event_text_subteam_highlight_me(struct t_weeslack_workspace *workspace,
                                       const char *text)
{
    const char *p;
    struct t_slack_subteam *st;

    if (!text || !workspace)
        return 0;

    for (p = strstr(text, "<!subteam^"); p; p = strstr(p + 1, "<!subteam^"))
    {
        const char *id_start = p + 10; /* after <!subteam^ */
        char sid[64];
        size_t n = 0;

        while (id_start[n] && id_start[n] != '|' && id_start[n] != '>' &&
               n + 1 < sizeof(sid))
        {
            sid[n] = id_start[n];
            n++;
        }
        sid[n] = '\0';
        if (!sid[0])
            continue;
        st = slack_subteam_search(sid);
        if (st && st->is_member)
            return 1;
    }
    return 0;
}

/* Prefs keyword list (case-insensitive substring match). */
static int
slack_event_text_keyword_highlight(struct t_weeslack_workspace *workspace,
                                    const char *text)
{
    char *copy, *tok, *save = NULL;
    int hit = 0;

    if (!workspace || !workspace->highlight_words || !text || !text[0])
        return 0;

    copy = strdup(workspace->highlight_words);
    if (!copy)
        return 0;
    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save))
    {
        while (*tok == ' ' || *tok == '\t')
            tok++;
        if (!tok[0])
            continue;
        if (weechat_strcasestr(text, tok))
        {
            hit = 1;
            break;
        }
    }
    free(copy);
    return hit;
}

/* 1 = DM / MPDM (always highlight). Threads inherit the parent kind. */
static int
slack_event_channel_is_private_chat(struct t_slack_channel *channel)
{
    struct t_slack_channel *parent;
    char parent_id[64];
    const char *rest, *us;
    size_t n;

    if (!channel)
        return 0;
    if (channel->type == SLACK_CHANNEL_TYPE_DM ||
        channel->type == SLACK_CHANNEL_TYPE_MPDM)
        return 1;
    if (channel->type != SLACK_CHANNEL_TYPE_THREAD || !channel->id)
        return 0;
    /* thread_<parentId>_<thread_ts> */
    if (strncmp(channel->id, "thread_", 7) != 0)
        return 0;
    rest = channel->id + 7;
    us = strchr(rest, '_');
    if (!us || us == rest)
        return 0;
    n = (size_t)(us - rest);
    if (n == 0 || n >= sizeof(parent_id))
        return 0;
    memcpy(parent_id, rest, n);
    parent_id[n] = '\0';
    parent = slack_channel_search(parent_id);
    if (!parent)
        return 0;
    return (parent->type == SLACK_CHANNEL_TYPE_DM ||
            parent->type == SLACK_CHANNEL_TYPE_MPDM);
}

/*
 * notify_* tags:
 *   - history: never highlight / never hotlist
 *   - DM + MPDM (group DM): always highlight
 *   - channels / private channels: highlight only on @mention / keyword /
 *     @channel|@here|@everyone / usergroup
 */
static const char *
slack_event_notify_tags(struct t_weeslack_workspace *workspace,
                        struct t_slack_channel *channel,
                        const char *text,
                        int history,
                        SlackTS msg_ts,
                        const char *user_id)
{
    int personal, broad, keyword, mention;
    int muted_mode;
    int is_priv;
    int self_msg = 0;

    if (history)
    {
        /*
         * wee-slack: backlog = ts <= last_read → no_log + logger_backlog.
         * Unread history (ts > last_read): still silent for hotlist, but
         * keep in WeeChat log (not no_log).
         */
        if (channel && !slack_ts_is_empty(channel->last_read) &&
            !slack_ts_is_empty(msg_ts) &&
            slack_ts_cmp(msg_ts, channel->last_read) <= 0)
            return "no_highlight,notify_none,no_log,logger_backlog";
        return "no_highlight,notify_none,log1,slack_history_unread";
    }

    if (workspace && workspace->my_user_id && user_id && user_id[0] &&
        strcmp(user_id, workspace->my_user_id) == 0)
        self_msg = 1;

    is_priv = slack_event_channel_is_private_chat(channel);

    personal = slack_event_text_mentions_me(workspace, text) ||
               slack_event_text_subteam_highlight_me(workspace, text);
    broad = slack_event_text_channel_highlight(text);
    keyword = slack_event_text_keyword_highlight(workspace, text);
    mention = personal || broad || keyword;

    /* Own outbound messages never highlight. */
    if (self_msg)
        return "no_highlight,notify_none,log1,self_msg";

    if (channel && channel->is_muted)
    {
        /* 0=none 1=personal_highlights 2=all_highlights 3=all */
        muted_mode = weechat_config_integer(
            weeslack_config.muted_channels_activity);
        if (muted_mode == 0)
            return "no_highlight,notify_none,log1";
        if (muted_mode == 3)
        {
            if (is_priv)
                return "notify_highlight,notify_private,log1";
            if (mention)
                return "notify_highlight,log1,slack_mention";
            return "no_highlight,notify_message,log1";
        }
        if (muted_mode == 1)
        {
            if (personal || keyword)
                return "notify_highlight,log1,slack_mention";
            return "no_highlight,notify_none,log1";
        }
        /* all_highlights */
        if (mention)
            return "notify_highlight,log1,slack_mention";
        return "no_highlight,notify_none,log1";
    }

    /* PM / group DM: every live message is a highlight. */
    if (is_priv)
        return "notify_highlight,notify_private,log1";

    /* Channels: mention only (no_highlight blocks buffer highlight_words). */
    if (mention)
        return "notify_highlight,log1,slack_mention";
    return "no_highlight,notify_message,log1";
}

/*
 * Build WeeChat buffer highlight_words: self nick(s), @handles for member
 * usergroups, plus prefs keywords (wee-slack style).
 */
void
slack_event_apply_highlight_words(struct t_weeslack_workspace *workspace)
{
    char buf[2048];
    size_t pos = 0;
    struct t_slack_user *me;
    struct t_slack_subteam *st;
    struct t_slack_channel *ch;
    const char *dn;

    if (!workspace)
        return;

    buf[0] = '\0';

#define HW_APPEND(s) do { \
    const char *_s = (s); \
    size_t _l; \
    if (!_s || !_s[0]) break; \
    _l = strlen(_s); \
    if (pos + _l + 2 >= sizeof(buf)) break; \
    if (pos > 0) buf[pos++] = ','; \
    memcpy(buf + pos, _s, _l); \
    pos += _l; \
    buf[pos] = '\0'; \
} while (0)

    if (workspace->my_user_id)
    {
        me = slack_user_search(workspace->my_user_id);
        dn = me ? slack_user_best_name(me) : NULL;
        if (dn && dn[0])
        {
            char at[256];
            HW_APPEND(dn);
            snprintf(at, sizeof(at), "@%.250s", dn);
            HW_APPEND(at);
        }
        if (me && me->name && me->name[0] &&
            (!dn || strcmp(me->name, dn) != 0))
        {
            char at[256];
            HW_APPEND(me->name);
            snprintf(at, sizeof(at), "@%.250s", me->name);
            HW_APPEND(at);
        }
    }

    for (st = slack_subteam_list_global(); st; st = st->next)
    {
        if (!st->is_member)
            continue;
        if (st->handle && st->handle[0])
        {
            char at[256];
            HW_APPEND(st->handle);
            if (st->handle[0] != '@')
            {
                snprintf(at, sizeof(at), "@%.250s", st->handle);
                HW_APPEND(at);
            }
        }
    }

    if (workspace->highlight_words && workspace->highlight_words[0])
    {
        char *copy = strdup(workspace->highlight_words);
        char *tok, *save = NULL;
        if (copy)
        {
            for (tok = strtok_r(copy, ",", &save); tok;
                 tok = strtok_r(NULL, ",", &save))
            {
                while (*tok == ' ' || *tok == '\t')
                    tok++;
                if (tok[0])
                    HW_APPEND(tok);
            }
            free(copy);
        }
    }

#undef HW_APPEND

    for (ch = slack_channel_list_global(); ch; ch = ch->next)
    {
        if (!ch->buffer)
            continue;
        if (ch->workspace && ch->workspace != workspace)
            continue;
        weechat_buffer_set(ch->buffer, "highlight_words",
                           buf[0] ? buf : "");
    }
}

static char *
slack_event_message_text(struct json_object *msg_json)
{
    struct json_object *text_obj, *blocks_obj;
    const char *text = NULL;
    char buf[4096];
    size_t pos = 0;
    char *raw = NULL;
    char *unesc;

    if (json_object_object_get_ex(msg_json, "text", &text_obj))
        text = json_object_get_string(text_obj);
    if (text && text[0])
        raw = strdup(text);
    else
    {
        buf[0] = '\0';
        if (json_object_object_get_ex(msg_json, "blocks", &blocks_obj))
            slack_blocks_collect_text(blocks_obj, buf, sizeof(buf), &pos);
        raw = buf[0] ? strdup(buf) : strdup("");
    }

    if (!raw)
        return strdup("");
    unesc = slack_event_unescape_html(raw);
    free(raw);
    return unesc ? unesc : strdup("");
}

static void
slack_event_process_message(struct t_weeslack_workspace *workspace,
                             struct t_slack_channel *channel,
                             struct json_object *msg_json,
                             int history)
{
    (void) history;

    struct json_object *ts_obj, *user_obj;
    const char *ts_str = NULL;
    const char *user_id = NULL;
    char *text_owned = NULL;
    const char *text = "";
    const char *subtype = NULL;
    int is_me = 0;

    json_object_object_get_ex(msg_json, "ts", &ts_obj);
    if (ts_obj)
        ts_str = json_object_get_string(ts_obj);

    json_object_object_get_ex(msg_json, "user", &user_obj);
    if (user_obj)
        user_id = json_object_get_string(user_obj);
    if (!user_id)
    {
        struct json_object *bot_obj;
        if (json_object_object_get_ex(msg_json, "bot_id", &bot_obj))
            user_id = json_object_get_string(bot_obj);
        else if (json_object_object_get_ex(msg_json, "username", &bot_obj))
            user_id = json_object_get_string(bot_obj);
    }

    text_owned = slack_event_message_text(msg_json);
    text = text_owned ? text_owned : "";

    struct json_object *subtype_obj;
    if (json_object_object_get_ex(msg_json, "subtype", &subtype_obj))
        subtype = json_object_get_string(subtype_obj);

    if (subtype && strcmp(subtype, "me_message") == 0)
        is_me = 1;

    SlackTS ts = slack_ts_new(ts_str);

    if (!channel)
    {
        free(text_owned);
        return;
    }

    /*
     * Live traffic only: reopen a buffer if the user closed it (model kept).
     * History must not recreate buffers for closed channels (rate-limit /
     * noise); use /cslack join|show or wait for a live message.
     */
    if (!history && !channel->buffer && workspace)
        slack_buffer_new(workspace, channel);

    /* handle subtypes */
    if (subtype && strcmp(subtype, "message_changed") == 0)
    {
        struct json_object *message_obj;
        free(text_owned);
        text_owned = NULL;
        if (json_object_object_get_ex(msg_json, "message", &message_obj))
        {
            struct json_object *new_ts_obj;
            char *new_text_owned;
            const char *new_ts_str = NULL;
            const char *new_text = "";

            json_object_object_get_ex(message_obj, "ts", &new_ts_obj);
            if (new_ts_obj)
                new_ts_str = json_object_get_string(new_ts_obj);

            new_text_owned = slack_event_message_text(message_obj);
            new_text = new_text_owned ? new_text_owned : "";

            SlackTS new_ts = slack_ts_new(new_ts_str);
            struct t_slack_message *msg = slack_message_search(channel->messages, new_ts);
            if (msg)
            {
                free(msg->text);
                msg->text = strdup(new_text);
                msg->is_edited = 1;
                slack_message_update(msg, message_obj);
                /* Prefer in-place rewrite (wee-slack hdata_update). */
                if (!slack_event_rewrite_message_line(workspace, channel, msg) &&
                    channel->buffer)
                {
                    const char *edit_color;
                    char *rendered = slack_event_render_formatting(new_text);
                    char *with_emoji = slack_event_apply_emoji_mode(
                        workspace, rendered ? rendered : new_text);
                    edit_color = weechat_config_string(
                        weeslack_config.color_edited_suffix);
                    if (!edit_color || !edit_color[0])
                        edit_color = "yellow";
                    weechat_printf_date_tags(
                        channel->buffer,
                        new_ts.sec,
                        "no_highlight,notify_none,slack_edited",
                        "%s(edited)%s\t%s %s(edited)%s",
                        weechat_color(edit_color),
                        weechat_color("reset"),
                        with_emoji ? with_emoji : new_text,
                        weechat_color(edit_color),
                        weechat_color("reset"));
                    free(rendered);
                    free(with_emoji);
                }
            }
            free(new_text_owned);
        }
        return;
    }

    if (subtype && strcmp(subtype, "message_deleted") == 0)
    {
        struct json_object *deleted_ts_obj;
        free(text_owned);
        if (json_object_object_get_ex(msg_json, "deleted_ts", &deleted_ts_obj))
        {
            SlackTS deleted_ts = slack_ts_new(
                json_object_get_string(deleted_ts_obj));
            struct t_slack_message *msg = slack_message_search(
                channel->messages, deleted_ts);
            if (msg)
            {
                msg->is_deleted = 1;
                if (!slack_event_rewrite_message_line(workspace, channel, msg) &&
                    channel->buffer)
                {
                    const char *del_color = weechat_config_string(
                        weeslack_config.color_deleted);
                    if (!del_color || !del_color[0])
                        del_color = "red";
                    weechat_printf_date_tags(
                        channel->buffer,
                        deleted_ts.sec,
                        "no_highlight,notify_none,slack_deleted",
                        "%s(deleted)%s\t%smessage deleted%s",
                        weechat_color(del_color),
                        weechat_color("reset"),
                        weechat_color(del_color),
                        weechat_color("reset"));
                }
            }
        }
        return;
    }

    if (subtype && (strcmp(subtype, "channel_topic") == 0 ||
                    strcmp(subtype, "channel_purpose") == 0))
    {
        struct json_object *topic_obj = NULL;
        const char *field = (strcmp(subtype, "channel_purpose") == 0)
            ? "purpose" : "topic";
        const char *topic = NULL;
        free(text_owned);
        if (json_object_object_get_ex(msg_json, field, &topic_obj) && topic_obj)
        {
            /* RTM may send a plain string or {"value":"..."} */
            if (json_object_is_type(topic_obj, json_type_string))
                topic = json_object_get_string(topic_obj);
            else if (json_object_is_type(topic_obj, json_type_object))
            {
                struct json_object *val;
                if (json_object_object_get_ex(topic_obj, "value", &val))
                    topic = json_object_get_string(val);
            }
        }
        if (!topic || !topic[0])
        {
            /* Fallback: message text after "set the channel topic: " */
            struct json_object *text_obj;
            if (json_object_object_get_ex(msg_json, "text", &text_obj))
                topic = json_object_get_string(text_obj);
        }
        if (topic && topic[0])
        {
            if (strcmp(field, "purpose") == 0)
            {
                free(channel->purpose);
                channel->purpose = strdup(topic);
            }
            else
            {
                free(channel->topic);
                channel->topic = strdup(topic);
            }

            if (channel->buffer)
            {
                const char *disp = slack_channel_display_topic(channel);
                weechat_buffer_set(channel->buffer, "title",
                                   disp ? disp : "");
                weechat_printf(channel->buffer,
                                "%s%s%s",
                                weechat_color("green"),
                                topic,
                                weechat_color("reset"));
            }
        }
        return;
    }

    if (subtype && strcmp(subtype, "channel_join") == 0)
    {
        if (channel->buffer && user_id)
        {
            struct t_slack_user *ju = slack_user_search(user_id);
            const char *jname = ju ? slack_user_best_name(ju) : user_id;
            weechat_printf(channel->buffer,
                            "%s--> %s has joined%s",
                            weechat_color("green"),
                            jname ? jname : user_id,
                            weechat_color("reset"));
            if (ju)
            {
                struct t_slack_buffer *sb =
                    slack_buffer_search_by_channel(channel->id);
                if (sb)
                    slack_buffer_add_nick(sb, ju);
            }
        }
        free(text_owned);
        return;
    }

    if (subtype && strcmp(subtype, "channel_leave") == 0)
    {
        if (channel->buffer && user_id)
        {
            struct t_slack_user *lu = slack_user_search(user_id);
            const char *lname = lu ? slack_user_best_name(lu) : user_id;
            weechat_printf(channel->buffer,
                            "%s<-- %s has left%s",
                            weechat_color("red"),
                            lname ? lname : user_id,
                            weechat_color("reset"));
            if (lu)
            {
                struct t_slack_buffer *sb =
                    slack_buffer_search_by_channel(channel->id);
                if (sb)
                    slack_buffer_remove_nick(sb, lu);
            }
        }
        free(text_owned);
        return;
    }

    if (subtype && (strcmp(subtype, "pinned_item") == 0 ||
                    strcmp(subtype, "unpinned_item") == 0))
    {
        int pinned = (strcmp(subtype, "pinned_item") == 0);
        if (channel->buffer)
        {
            struct t_slack_user *pu = user_id ? slack_user_search(user_id) : NULL;
            const char *pname = pu ? slack_user_best_name(pu)
                : (user_id ? user_id : "?");
            weechat_printf(channel->buffer,
                            "%s%s a message%s%s",
                            weechat_prefix("network"),
                            pinned ? "pinned" : "unpinned",
                            pname ? " — " : "",
                            pname ? pname : "");
        }
        free(text_owned);
        return;
    }

    if (subtype && strcmp(subtype, "channel_name") == 0)
    {
        struct json_object *name_obj;
        free(text_owned);
        if (json_object_object_get_ex(msg_json, "name", &name_obj))
        {
            const char *n = json_object_get_string(name_obj);
            if (n && n[0])
            {
                free(channel->name);
                channel->name = strdup(n);
                if (channel->buffer)
                {
                    char short_name[128];
                    snprintf(short_name, sizeof(short_name), "#%s", n);
                    weechat_buffer_set(channel->buffer, "short_name", short_name);
                    weechat_buffer_set(channel->buffer,
                                       "localvar_set_channel", n);
                    weechat_printf(channel->buffer,
                                    "%schannel renamed to #%s",
                                    weechat_prefix("network"), n);
                }
            }
        }
        return;
    }

    /* check for thread reply */
    struct json_object *thread_ts_obj;
    const char *thread_ts = NULL;
    if (json_object_object_get_ex(msg_json, "thread_ts", &thread_ts_obj))
        thread_ts = json_object_get_string(thread_ts_obj);

    struct t_slack_channel *display_channel = channel;

    /* thread replies have thread_ts but not reply_count */
    struct json_object *reply_count_obj;
    int is_parent = (thread_ts &&
                     json_object_object_get_ex(msg_json, "reply_count",
                                               &reply_count_obj));

    if (thread_ts && !is_parent)
    {
        int show_in_parent = weechat_config_boolean(
            weeslack_config.thread_messages_in_channel);
        struct t_slack_channel *thread = slack_thread_channel_find(channel, thread_ts);
        if (!thread)
        {
            char topic_buf[256];
            snprintf(topic_buf, sizeof(topic_buf), "Thread: %s", thread_ts);
            thread = slack_thread_channel_create(channel, thread_ts, topic_buf);
        }

        /*
         * look.auto_open_threads:
         *   0=off  1=subscribed or @mention  2=all live replies
         * Mode 2 storms buffers + conversations.replies — opt-in only.
         * Explicit: /cslack thread <ts>.
         */
        if (thread && !thread->buffer && !history)
        {
            int mode = weechat_config_integer(
                weeslack_config.auto_open_threads);
            int open_it = 0;
            struct t_slack_message *parent_msg;

            if (mode >= 2)
                open_it = 1;
            else if (mode == 1)
            {
                open_it = thread->is_subscribed;
                if (!open_it && text && text[0] &&
                    slack_event_text_mentions_me(workspace, text))
                    open_it = 1;
                if (!open_it)
                {
                    parent_msg = slack_message_search(
                        channel->messages, slack_ts_new(thread_ts));
                    if (parent_msg && parent_msg->subscribed)
                        open_it = 1;
                }
            }
            if (open_it)
            {
                slack_buffer_new(workspace, thread);
                {
                    struct t_slack_buffer *tb =
                        slack_buffer_search_by_channel(thread->id);
                    /* message: thread lines use notify_message / highlight */
                    if (tb)
                        weechat_buffer_set(tb->buffer, "notify", "message");
                }
                slack_event_fetch_replies(workspace, thread);
            }
        }

        /* Prefer open thread buffer when not broadcasting into parent */
        if (thread && thread->buffer && !show_in_parent)
            display_channel = thread;
        else
            display_channel = channel;
    }

    /* create and store the message */
    struct t_slack_message *msg = slack_message_new(ts, user_id, text);
    if (!msg)
    {
        free(text_owned);
        return;
    }

    slack_message_update(msg, msg_json);

    /* if this is a parent message with reply_count, show in parent channel */
    if (is_parent)
    {
        struct t_slack_message *existing_p =
            slack_message_search(channel->messages, ts);

        if (existing_p)
        {
            slack_message_free(msg);
            free(text_owned);
            return;
        }
        channel->messages = slack_message_prepend(channel->messages, msg);

        if (channel->buffer)
        {
            int rc = json_object_get_int(reply_count_obj);
            struct t_slack_user *user = user_id ? slack_user_search(user_id) : NULL;
            char *nick_str = slack_event_format_user(user, user_id, channel);
            char *formatted_text = slack_event_render_formatting(text);
            char *emoji_text = slack_event_apply_emoji_mode(workspace, formatted_text);
            char *formatted = slack_event_format_mentions(workspace, emoji_text, channel);
            char *reactions = slack_event_format_reactions(workspace, msg_json);
            char tags[256];
            char *ts_tag = slack_ts_to_string(ts);
            const char *thread_color = weechat_config_string(
                weeslack_config.color_thread_suffix);
            const char *suffix_color = "cyan";

            if (thread_color && thread_color[0] &&
                strcmp(thread_color, "multiple") == 0)
            {
                /* reuse nick color already applied in nick_str; use a fixed
                 * contrast default for the bracket text */
                if (user)
                {
                    const char *uc = slack_user_get_color(user);
                    if (uc && uc[0])
                        suffix_color = uc;
                }
            }
            else if (thread_color && thread_color[0])
                suffix_color = thread_color;

            snprintf(tags, sizeof(tags),
                     "%s,slack_ts_%s",
                     slack_event_notify_tags(workspace, channel, text, history,
                                             ts, user_id),
                     ts_tag ? ts_tag : "0");

            /* wee-slack style: [ Thread: $hash Replies: N ] */
            {
                const char *h = msg->hash;
                if (h && h[0])
                {
                    weechat_printf_date_tags(
                        channel->buffer,
                        ts.sec,
                        tags,
                        "%s\t%s%s  %s[ Thread: $%s Replies: %d ]%s",
                        nick_str,
                        formatted ? formatted : "",
                        reactions ? reactions : "",
                        weechat_color(suffix_color),
                        h, rc,
                        weechat_color("reset"));
                }
                else
                {
                    weechat_printf_date_tags(
                        channel->buffer,
                        ts.sec,
                        tags,
                        "%s\t%s%s  %s[%d replies]%s",
                        nick_str,
                        formatted ? formatted : "",
                        reactions ? reactions : "",
                        weechat_color(suffix_color),
                        rc,
                        weechat_color("reset"));
                }
            }

            if (ts_tag)
            {
                free(channel->last_message_ts);
                channel->last_message_ts = strdup(ts_tag);
                weechat_buffer_set(channel->buffer,
                                   "localvar_set_slack_timestamp", ts_tag);
            }
            free(ts_tag);

            free(nick_str);
            free(formatted_text);
            free(emoji_text);
            free(formatted);
            free(reactions);
        }
        /* Thread parents can still carry file shares. */
        if ((!history || g_history_auto_download) && channel->buffer)
            slack_event_auto_download_message_files(workspace, channel,
                                                     msg_json, channel->buffer);
        free(text_owned);
        return;
    }

    /* store in the display channel (may be thread channel) — dedupe on re-entry */
    {
        struct t_slack_message *existing =
            slack_message_search(display_channel->messages, ts);

        if (existing)
        {
            slack_message_free(msg);
            msg = existing;
            /*
             * History already painted this ts (cache seed or prior page).
             * Never re-print — that was the main source of doubles.
             * Live file-defer re-entry continues to print (force_print).
             */
            if (history)
            {
                free(text_owned);
                return;
            }
        }
        else
            display_channel->messages =
                slack_message_prepend(display_channel->messages, msg);
    }

    /* LMDB write-through for live + history paint re-entry (idempotent). */
    if (!history && channel && channel->id &&
        channel->type != SLACK_CHANNEL_TYPE_THREAD)
        slack_cache_put_message(workspace, channel->id, msg_json);

    /*
     * Live messages with remote files: download first, then print + /icat so
     * Kitty lines sit under the [file] link (same as history phase 2).
     */
    if (!history && !g_force_print_with_files && display_channel->buffer &&
        (weechat_config_boolean(weeslack_config.auto_download_files) ||
         weechat_config_boolean(weeslack_config.icat_enabled)))
    {
        struct t_slack_hist_gate *gate = calloc(1, sizeof(*gate));
        int rem_before;

        if (gate)
        {
            gate->workspace = workspace;
            gate->live_channel = display_channel;
            gate->live_msg = json_object_get(msg_json);
            gate->remaining = 1; /* hold while registering downloads */
            rem_before = gate->remaining;
            if (gate->live_msg)
                slack_event_history_prep_message_files(
                    workspace, display_channel, msg_json,
                    display_channel->buffer, gate);
            if (gate->remaining > rem_before)
            {
                /* At least one network download — print after they finish. */
                free(text_owned);
                slack_event_hist_gate_done_one(gate); /* release hold */
                return;
            }
            /* Nothing to fetch — fall through and print now. */
            if (gate->live_msg)
                json_object_put(gate->live_msg);
            free(gate);
        }
    }

    /* display in buffer */
    if (display_channel->buffer)
    {
        struct t_slack_user *user = user_id ? slack_user_search(user_id) : NULL;
        char *nick_str = slack_event_format_user(user, user_id, display_channel);
        char *formatted_text = slack_event_render_formatting(text);
        char *emoji_text = slack_event_apply_emoji_mode(workspace, formatted_text);
        char *formatted = slack_event_format_mentions(workspace, emoji_text, channel);
        char *reactions = slack_event_format_reactions(workspace, msg_json);
        char *files = slack_event_format_files(msg_json);
        char *attachments = slack_event_format_attachments(msg_json);
        char tags[256];
        char *ts_tag = slack_ts_to_string(ts);
        const char *bcast = "";
        char bcast_buf[64];
        char me_buf[768];
        int is_broadcast = (subtype &&
                            strcmp(subtype, "thread_broadcast") == 0);

        if ((thread_ts && !is_parent && display_channel == channel) ||
            is_broadcast)
        {
            const char *pfx = weechat_config_string(
                weeslack_config.thread_broadcast_prefix);
            if (!pfx || !pfx[0])
                pfx = is_broadcast ? "broadcast" : "thread";
            /* Prefix when showing a reply in the parent (config, no open
             * thread buffer, or explicit thread_broadcast). */
            snprintf(bcast_buf, sizeof(bcast_buf), " %s[%s]%s",
                     weechat_color("cyan"), pfx, weechat_color("reset"));
            bcast = bcast_buf;
        }

        /* /me style: * nick does something */
        if (is_me)
        {
            const char *plain_nick = user ? slack_user_best_name(user)
                : (user_id ? user_id : "?");
            snprintf(me_buf, sizeof(me_buf), "%s* %s %s%s%s",
                     weechat_color("magenta"),
                     plain_nick ? plain_nick : "?",
                     formatted ? formatted : "",
                     reactions ? reactions : "",
                     weechat_color("reset"));
        }

        snprintf(tags, sizeof(tags),
                 "%s,slack_ts_%s%s",
                 slack_event_notify_tags(workspace, display_channel, text,
                                         history, ts, user_id),
                 ts_tag ? ts_tag : "0",
                 is_me ? ",slack_me" : "");

        /*
         * File-only messages (empty text): keep nick + [file] on one line so
         * we don't leave a blank "nick\t" then a second line for the file.
         */
        if (is_me)
        {
            weechat_printf_date_tags(
                display_channel->buffer,
                ts.sec,
                tags,
                " \t%s%s%s%s",
                me_buf,
                (files && files[0] &&
                 (!formatted || !formatted[0])) ? " " : "",
                (files && files[0] &&
                 (!formatted || !formatted[0])) ? files : "",
                bcast);
        }
        else if (files && files[0] && (!formatted || !formatted[0]))
        {
            weechat_printf_date_tags(
                display_channel->buffer,
                ts.sec,
                tags,
                "%s\t%s%s%s",
                nick_str,
                files,
                reactions ? reactions : "",
                bcast);
        }
        else
        {
            weechat_printf_date_tags(
                display_channel->buffer,
                ts.sec,
                tags,
                "%s\t%s%s%s",
                nick_str,
                formatted ? formatted : "",
                reactions ? reactions : "",
                bcast);
            if (files && files[0])
            {
                weechat_printf_date_tags(
                    display_channel->buffer,
                    ts.sec,
                    tags,
                    "%s\t%s",
                    "",
                    files);
            }
        }

        if (ts_tag)
        {
            free(display_channel->last_message_ts);
            display_channel->last_message_ts = strdup(ts_tag);
            if (display_channel->buffer)
                weechat_buffer_set(display_channel->buffer,
                                   "localvar_set_slack_timestamp", ts_tag);
            /* also update parent when displaying a reply there */
            if (display_channel != channel && channel)
            {
                free(channel->last_message_ts);
                channel->last_message_ts = strdup(ts_tag);
                if (channel->buffer)
                    weechat_buffer_set(channel->buffer,
                                       "localvar_set_slack_timestamp", ts_tag);
            }
        }
        free(ts_tag);

        /*
         * Auto-download + /icat for live messages always; for history only
         * when the fetch asked for it (focus / loadhistory / catch-up).
         * Live: if g_icat_immediate is already set (phase2 after prep), keep
         * it; otherwise force immediate so previews sit under this line.
         * History paint sets g_icat_immediate around the whole batch.
         */
        if (!history || g_history_auto_download)
        {
            int prev_imm = g_icat_immediate;

            if (!history && !g_icat_immediate)
                g_icat_immediate = 1;
            slack_event_auto_download_message_files(workspace, channel,
                                                     msg_json,
                                                     display_channel->buffer);
            g_icat_immediate = prev_imm;
        }

        if (attachments && attachments[0])
        {
            weechat_printf_date_tags(
                display_channel->buffer,
                ts.sec,
                tags,
                "%s\t%s",
                "",
                attachments);
        }

        /* Custom emoji images via /icat (live; gated on icat_enabled + /icat). */
        if (!history && text && text[0])
            slack_event_custom_emoji_icat(workspace, display_channel->buffer,
                                          text);

        free(nick_str);
        free(formatted_text);
        free(emoji_text);
        free(formatted);
        free(reactions);
        free(files);
        free(attachments);

        /* unhide_buffers_with_activity (live only, skip muted) */
        if (!history && display_channel->buffer &&
            !display_channel->is_muted &&
            weechat_config_boolean(weeslack_config.unhide_buffers_with_activity))
        {
            if (weechat_buffer_get_integer(display_channel->buffer, "hidden"))
                weechat_buffer_set(display_channel->buffer, "hidden", "0");
        }

        /*
         * notify_subscribed_threads: 0=auto (only if not showing in channel
         * and not auto-opening threads), 1=always, 2=never.
         */
        if (!history && thread_ts && thread_ts[0] && channel &&
            channel->is_subscribed && workspace)
        {
            int mode = weechat_config_integer(
                weeslack_config.notify_subscribed_threads);
            int do_notify = 0;

            if (mode == 1)
                do_notify = 1;
            else if (mode == 0)
            {
                int in_ch = weechat_config_boolean(
                    weeslack_config.thread_messages_in_channel);
                if (!in_ch)
                    do_notify = 1;
            }
            if (do_notify)
            {
                const char *cname = channel->name ? channel->name : channel->id;
                SLACK_WS_PRINTF(
                    workspace,
                    "%ssubscribed thread in #%s: %s",
                    weechat_prefix("network"),
                    cname,
                    text && text[0] ? text : "(reply)");
            }
        }
    }
    free(text_owned);
}

void
slack_event_handle(struct t_weeslack_workspace *workspace,
                    struct json_object *json)
{
    struct json_object *type_obj;

    if (!workspace || !json)
        return;

    if (!json_object_object_get_ex(json, "type", &type_obj))
        return;

    const char *type = slack_json_str(type_obj, NULL);
    if (!type || !type[0])
        return;

    if (strcmp(type, "hello") == 0)
    {
        struct t_gui_buffer *cur;
        struct t_slack_buffer *sbuf;

        workspace->connected = 1;
        workspace->connecting = 0;
        if (workspace->ws)
            workspace->ws->reconnect_delay = 1;
        SLACK_WS_PRINTF(workspace, "%sweeslack: connected to %s as %s",
                        weechat_prefix("network"),
                        workspace->name,
                        workspace->my_user_id ? workspace->my_user_id : "?");
        /* Subscribe to presence so Here/Away nicklist can update (wee-slack). */
        slack_event_presence_subscribe(workspace);
        /*
         * After reconnect: first load if this buffer was never seeded
         * (DMs were going through catch-up-only + 3-day floor → empty).
         * Already-loaded buffers catch up (day-capped on channels).
         * Other buffers wait for focus. Do not stampede all channels.
         */
        cur = weechat_current_buffer();
        sbuf = cur ? slack_buffer_search(cur) : NULL;
        if (sbuf && sbuf->workspace == workspace && sbuf->channel)
        {
            struct t_slack_channel *ch = sbuf->channel;

            if (ch->history_state == 0 || ch->history_state == 1)
                slack_event_fetch_history(workspace, ch);
            else if (ch->history_state == 3)
                slack_event_fetch_history_catchup(workspace, ch, 1);
        }
        return;
    }

    /* Server asks client to disconnect and open a new RTM session */
    if (strcmp(type, "goodbye") == 0)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: server goodbye — reconnecting…",
                        weechat_prefix("network"));
        workspace->connected = 0;
        if (workspace->ws)
            slack_ws_reconnect(workspace->ws);
        return;
    }

    /* Prefer this URL on next reconnect (still re-issue rtm.connect as backup). */
    if (strcmp(type, "reconnect_url") == 0)
    {
        struct json_object *url_obj;
        if (json_object_object_get_ex(json, "url", &url_obj))
        {
            const char *url = json_object_get_string(url_obj);
            if (url && url[0])
            {
                free(workspace->ws_url);
                workspace->ws_url = strdup(url);
            }
        }
        return;
    }

    if (strcmp(type, "error") == 0)
    {
        struct json_object *err_obj, *code_obj, *msg_obj;
        int code = 0;
        const char *emsg = NULL;

        if (json_object_object_get_ex(json, "error", &err_obj))
        {
            if (json_object_object_get_ex(err_obj, "code", &code_obj))
                code = json_object_get_int(code_obj);
            if (json_object_object_get_ex(err_obj, "msg", &msg_obj))
                emsg = json_object_get_string(msg_obj);
        }
        SLACK_WS_PRINTF(workspace, "%sweeslack: RTM error %d: %s",
                        weechat_prefix("error"), code,
                        emsg ? emsg : "(no message)");
        /* fatal-ish codes: force reconnect with fresh rtm.connect */
        if (code == 1 || code == 2 || code == 3)
        {
            workspace->connected = 0;
            if (workspace->ws)
                slack_ws_reconnect(workspace->ws);
        }
        return;
    }

    if (strcmp(type, "message") == 0)
    {
        struct json_object *channel_obj;
        const char *channel_id = NULL;

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);

        struct t_slack_channel *channel = channel_id
            ? slack_channel_search(channel_id) : NULL;

        /* open buffer on first message if we missed it in conversations.list */
        if (!channel && channel_id)
        {
            channel = slack_channel_new(channel_id, channel_id,
                                        SLACK_CHANNEL_TYPE_CHANNEL);
            if (channel)
                slack_channel_set_workspace(channel, workspace);
            if (channel)
                channel->is_member = 1;
        }

        slack_event_process_message(workspace, channel, json, 0);
        return;
    }

    if (strcmp(type, "reaction_added") == 0 ||
        strcmp(type, "reaction_removed") == 0)
    {
        slack_event_handle_reaction(workspace, json);
        return;
    }

    if (strcmp(type, "user_typing") == 0)
    {
        struct json_object *channel_obj, *user_obj;
        const char *channel_id = NULL;
        const char *user_id = NULL;

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (json_object_object_get_ex(json, "user", &user_obj))
            user_id = json_object_get_string(user_obj);

        if (channel_id && user_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            struct t_slack_user *u = slack_user_search(user_id);
            const char *name = u ? slack_user_best_name(u) : user_id;

            if (ch)
                slack_buffer_set_typing(ch, name);
        }
        return;
    }

    if (strcmp(type, "presence_change") == 0 ||
        strcmp(type, "manual_presence_change") == 0)
    {
        struct json_object *presence_obj, *user_obj, *users_obj;
        const char *presence = NULL;
        int is_manual = (strcmp(type, "manual_presence_change") == 0);

        if (json_object_object_get_ex(json, "presence", &presence_obj))
            presence = json_object_get_string(presence_obj);
        if (!presence || !presence[0])
            return;

        /* Batch form: { "users": ["U1","U2"], "presence": "active" } */
        if (json_object_object_get_ex(json, "users", &users_obj) &&
            json_object_is_type(users_obj, json_type_array))
        {
            int n = json_object_array_length(users_obj);
            int i;
            for (i = 0; i < n; i++)
            {
                struct json_object *u = json_object_array_get_idx(users_obj, i);
                const char *user_id = json_object_get_string(u);
                struct t_slack_user *user = user_id ? slack_user_search(user_id)
                    : NULL;
                if (!user)
                    continue;
                free(user->presence);
                user->presence = strdup(presence);
                slack_buffer_update_user_presence(user);
                if (workspace->my_user_id && user_id &&
                    strcmp(user_id, workspace->my_user_id) == 0)
                {
                    free(workspace->my_presence);
                    workspace->my_presence = strdup(presence);
                    if (is_manual)
                        workspace->my_manual_away =
                            (strcmp(presence, "away") == 0);
                    weechat_bar_item_update("slack_away");
                }
            }
        }

        /* Single form: { "user": "U1", "presence": "away" } */
        if (json_object_object_get_ex(json, "user", &user_obj))
        {
            const char *user_id = json_object_get_string(user_obj);
            struct t_slack_user *user = user_id ? slack_user_search(user_id)
                : NULL;
            if (user)
            {
                free(user->presence);
                user->presence = strdup(presence);
                slack_buffer_update_user_presence(user);
            }
            if (workspace->my_user_id && user_id &&
                strcmp(user_id, workspace->my_user_id) == 0)
            {
                free(workspace->my_presence);
                workspace->my_presence = strdup(presence);
                if (is_manual)
                    workspace->my_manual_away =
                        (strcmp(presence, "away") == 0);
                weechat_bar_item_update("slack_away");
            }
        }
        return;
    }

    if (strcmp(type, "pref_change") == 0)
    {
        struct json_object *name_obj, *value_obj;
        const char *pref = NULL;
        const char *value = NULL;

        if (json_object_object_get_ex(json, "name", &name_obj))
            pref = json_object_get_string(name_obj);
        if (json_object_object_get_ex(json, "value", &value_obj))
            value = json_object_get_string(value_obj);

        if (pref && value && strcmp(pref, "highlight_words") == 0)
        {
            free(workspace->highlight_words);
            workspace->highlight_words = value[0] ? strdup(value) : NULL;
            slack_event_apply_highlight_words(workspace);
            SLACK_WS_PRINTF(workspace,
                            "%shighlight words updated from Slack prefs",
                            weechat_prefix("network"));
            return;
        }

        if (pref && value && strcmp(pref, "muted_channels") == 0)
        {
            /* Reset all, then apply list (value is comma-separated ids). */
            struct t_slack_channel *ch;
            char *copy, *tok, *save = NULL;
            int muted_n = 0;

            for (ch = slack_channel_list_global(); ch; ch = ch->next)
            {
                if (ch->is_muted)
                {
                    struct t_slack_buffer *sbuf =
                        slack_buffer_search_by_channel(ch->id);
                    ch->is_muted = 0;
                    if (sbuf)
                        slack_buffer_set_muted(sbuf, 0);
                }
            }

            copy = strdup(value);
            if (copy)
            {
                for (tok = strtok_r(copy, ",", &save); tok;
                     tok = strtok_r(NULL, ",", &save))
                {
                    struct t_slack_buffer *sbuf;
                    while (*tok == ' ')
                        tok++;
                    if (!tok[0])
                        continue;
                    ch = slack_channel_search(tok);
                    if (!ch)
                        continue;
                    ch->is_muted = 1;
                    sbuf = slack_buffer_search_by_channel(ch->id);
                    if (sbuf)
                        slack_buffer_set_muted(sbuf, 1);
                    muted_n++;
                }
                free(copy);
            }
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: mute prefs updated (%d channel%s)",
                            weechat_prefix("network"), muted_n,
                            muted_n == 1 ? "" : "s");
        }
        else if (pref && value && strcmp(pref, "highlight_words") == 0)
        {
            /* Apply highlight words to all channel buffers. */
            struct t_slack_channel *ch;
            for (ch = slack_channel_list_global(); ch; ch = ch->next)
            {
                if (ch->buffer)
                    weechat_buffer_set(ch->buffer, "highlight_words", value);
            }
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: highlight words updated",
                            weechat_prefix("network"));
        }
        return;
    }

    if (strcmp(type, "channel_marked") == 0 ||
        strcmp(type, "group_marked") == 0 ||
        strcmp(type, "im_marked") == 0 ||
        strcmp(type, "mpim_marked") == 0)
    {
        struct json_object *channel_obj, *ts_obj;
        const char *channel_id = NULL;
        const char *ts_str = NULL;

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (json_object_object_get_ex(json, "ts", &ts_obj))
            ts_str = json_object_get_string(ts_obj);

        if (channel_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            if (ch)
            {
                if (ts_str)
                    ch->last_read = slack_ts_new(ts_str);
                ch->unread_count = 0;
                if (ch->buffer)
                    slack_buffer_clear_hotlist(ch->buffer);
            }
        }
        return;
    }

    if (strcmp(type, "subteam_created") == 0 ||
        strcmp(type, "subteam_updated") == 0)
    {
        struct json_object *subteam_obj;
        if (json_object_object_get_ex(json, "subteam", &subteam_obj))
        {
            struct json_object *id_obj;
            if (json_object_object_get_ex(subteam_obj, "id", &id_obj))
            {
                const char *subteam_id = slack_json_str(id_obj, NULL);
                struct t_slack_subteam *st;
                char *old_handle = NULL;
                int was_update = (strcmp(type, "subteam_updated") == 0);

                if (!subteam_id || !subteam_id[0])
                    return;
                st = slack_subteam_search_ws(workspace, subteam_id);

                if (!st)
                    st = slack_subteam_new(subteam_id, subteam_id, workspace);

                if (st)
                {
                    struct json_object *name_obj;
                    struct json_object *handle_obj;
                    struct json_object *desc_obj;

                    if (st->handle)
                        old_handle = strdup(st->handle);

                    if (json_object_object_get_ex(subteam_obj, "name", &name_obj))
                    {
                        char *tmp = slack_json_strdup(name_obj);
                        if (tmp)
                        {
                            free(st->name);
                            st->name = tmp;
                        }
                    }
                    if (json_object_object_get_ex(subteam_obj, "handle",
                                                   &handle_obj))
                    {
                        char *tmp = slack_json_strdup(handle_obj);
                        if (tmp || !json_object_is_type(handle_obj,
                                                        json_type_string))
                        {
                            free(st->handle);
                            st->handle = tmp;
                        }
                    }
                    if (json_object_object_get_ex(subteam_obj, "description",
                                                   &desc_obj))
                    {
                        char *tmp = slack_json_strdup(desc_obj);
                        if (tmp || !json_object_is_type(desc_obj,
                                                        json_type_string))
                        {
                            free(st->description);
                            st->description = tmp;
                        }
                    }

                    /* users array on RTM subteam update */
                    {
                        struct json_object *users_obj;
                        if (json_object_object_get_ex(subteam_obj, "users",
                                                       &users_obj) &&
                            json_object_is_type(users_obj, json_type_array))
                        {
                            int uc = json_object_array_length(users_obj);
                            char **members;
                            int filled = 0;
                            int j;
                            if (uc < 0)
                                uc = 0;
                            if (uc > 5000)
                                uc = 5000;
                            members = calloc((size_t)uc ? (size_t)uc : 1,
                                             sizeof(char *));
                            if (members)
                            {
                                for (j = 0; j < st->members_count; j++)
                                    free(st->members[j]);
                                free(st->members);
                                for (j = 0; j < uc; j++)
                                {
                                    struct json_object *u =
                                        json_object_array_get_idx(users_obj, j);
                                    char *s = slack_json_strdup(u);
                                    if (s)
                                        members[filled++] = s;
                                }
                                st->members = members;
                                st->members_count = filled;
                            }
                        }
                    }
                    slack_subteam_set_member_flag(st, workspace->my_user_id);
                    slack_event_apply_highlight_words(workspace);

                    if (was_update &&
                        weechat_config_boolean(
                            weeslack_config.notify_usergroup_handle_updated) &&
                        st->handle &&
                        (!old_handle ||
                         strcmp(old_handle, st->handle) != 0))
                    {
                        SLACK_WS_PRINTF(
                            workspace,
                            "%susergroup handle updated: %s%s%s → @%s",
                            weechat_prefix("network"),
                            old_handle ? "@" : "",
                            old_handle ? old_handle : "(new)",
                            old_handle ? "" : "",
                            st->handle);
                    }
                    free(old_handle);
                }
            }
        }
        return;
    }

    if (strcmp(type, "file_created") == 0 ||
        strcmp(type, "file_shared") == 0)
    {
        /*
         * Redundant with the message event (which carries files/file and
         * is formatted + auto-downloaded). Old RTM often only has file_id
         * → printed "[file: ?]" and doubled the share in the buffer.
         */
        return;
    }

    if (strcmp(type, "emoji_changed") == 0)
    {
        /* refresh custom emoji map */
        slack_event_fetch_emoji(workspace);
        return;
    }

    if (strcmp(type, "thread_subscribed") == 0 ||
        strcmp(type, "thread_unsubscribed") == 0 ||
        strcmp(type, "thread_marked") == 0)
    {
        struct json_object *sub_obj, *ch_obj, *ts_obj, *lr_obj;
        const char *cid = NULL, *tts = NULL, *last_read = NULL;
        int sub = (strcmp(type, "thread_subscribed") == 0);
        int marked = (strcmp(type, "thread_marked") == 0);
        struct t_slack_channel *parent, *thread;
        struct t_slack_message *msg;

        if (json_object_object_get_ex(json, "subscription", &sub_obj))
        {
            if (json_object_object_get_ex(sub_obj, "channel", &ch_obj))
                cid = json_object_get_string(ch_obj);
            if (json_object_object_get_ex(sub_obj, "thread_ts", &ts_obj))
                tts = json_object_get_string(ts_obj);
            if (json_object_object_get_ex(sub_obj, "last_read", &lr_obj))
                last_read = json_object_get_string(lr_obj);
        }
        if (cid && tts)
        {
            parent = slack_channel_search(cid);
            if (parent)
            {
                msg = slack_message_search(parent->messages, slack_ts_new(tts));
                if (msg && !marked)
                    msg->subscribed = sub ? 1 : 0;
            }
            if (parent)
            {
                thread = slack_thread_channel_find(parent, tts);
                if (thread)
                {
                    if (!marked)
                    {
                        thread->is_subscribed = sub ? 1 : 0;
                        if (thread->buffer)
                            weechat_buffer_set(thread->buffer, "notify",
                                               sub ? "message" : "none");
                    }
                    if (last_read && last_read[0])
                    {
                        thread->last_read = slack_ts_new(last_read);
                        thread->unread_count = 0;
                        if (thread->buffer)
                            slack_buffer_clear_hotlist(thread->buffer);
                    }
                }
            }
            if (!marked)
            {
                SLACK_WS_PRINTF(workspace,
                                "%sthread %s %s",
                                weechat_prefix("network"),
                                tts,
                                sub ? "subscribed" : "unsubscribed");
            }
        }
        return;
    }

    /* member_joined_channel / member_left_channel (not message subtypes) */
    if (strcmp(type, "member_joined_channel") == 0 ||
        strcmp(type, "member_left_channel") == 0)
    {
        struct json_object *channel_obj, *user_obj;
        const char *channel_id = NULL;
        const char *user_id = NULL;
        int joined = (strcmp(type, "member_joined_channel") == 0);

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (json_object_object_get_ex(json, "user", &user_obj))
            user_id = json_object_get_string(user_obj);

        if (channel_id && user_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            struct t_slack_user *u = slack_user_search(user_id);
            const char *name = u ? slack_user_best_name(u) : user_id;
            struct t_slack_buffer *sbuf;

            if (ch && ch->buffer)
            {
                weechat_printf(ch->buffer,
                                "%s%s %s has %s%s",
                                weechat_color(joined ? "green" : "red"),
                                joined ? "-->" : "<--",
                                name ? name : user_id,
                                joined ? "joined" : "left",
                                weechat_color("reset"));
            }

            sbuf = channel_id ? slack_buffer_search_by_channel(channel_id)
                              : NULL;
            if (sbuf)
            {
                if (!u)
                    u = slack_user_new(user_id, user_id, workspace);
                if (joined && u)
                    slack_buffer_add_nick(sbuf, u);
                else if (!joined && u)
                    slack_buffer_remove_nick(sbuf, u);
            }
        }
        return;
    }

    if (strcmp(type, "user_change") == 0)
    {
        struct json_object *user_obj;
        if (json_object_object_get_ex(json, "user", &user_obj))
        {
            struct json_object *id_obj;
            const char *uid = NULL;
            if (json_object_object_get_ex(user_obj, "id", &id_obj))
                uid = json_object_get_string(id_obj);
            if (uid && uid[0])
            {
                struct t_slack_user *user = slack_user_search(uid);
                if (!user)
                {
                    struct json_object *name_obj;
                    const char *uname = uid;
                    if (json_object_object_get_ex(user_obj, "name", &name_obj))
                        uname = json_object_get_string(name_obj);
                    user = slack_user_new(uid, uname && uname[0] ? uname : uid,
                                          workspace);
                }
                if (user)
                {
                    struct t_slack_channel *ch;
                    char status_title[512];

                    slack_user_update(user, user_obj);
                    slack_buffer_update_user_presence(user);

                    /* wee-slack: mirror status onto the 1:1 DM title */
                    for (ch = slack_channel_list_global(); ch; ch = ch->next)
                    {
                        if (ch->type != SLACK_CHANNEL_TYPE_DM || !ch->buffer ||
                            !ch->user_id || strcmp(ch->user_id, uid) != 0)
                            continue;
                        if (user->status_text && user->status_text[0])
                        {
                            if (user->status_emoji && user->status_emoji[0])
                                snprintf(status_title, sizeof(status_title),
                                         "%s %s", user->status_emoji,
                                         user->status_text);
                            else
                                snprintf(status_title, sizeof(status_title),
                                         "%s", user->status_text);
                        }
                        else
                            status_title[0] = '\0';
                        weechat_buffer_set(ch->buffer, "title", status_title);
                    }
                }
            }
        }
        return;
    }

    if (strcmp(type, "channel_rename") == 0 ||
        strcmp(type, "group_rename") == 0)
    {
        struct json_object *channel_obj;
        if (json_object_object_get_ex(json, "channel", &channel_obj))
        {
            struct json_object *id_obj, *name_obj;
            const char *cid = NULL, *cname = NULL;
            if (json_object_object_get_ex(channel_obj, "id", &id_obj))
                cid = json_object_get_string(id_obj);
            if (json_object_object_get_ex(channel_obj, "name", &name_obj))
                cname = json_object_get_string(name_obj);
            if (cid && cname && cname[0])
            {
                struct t_slack_channel *ch = slack_channel_search(cid);
                if (ch)
                {
                    free(ch->name);
                    ch->name = strdup(cname);
                    if (ch->buffer)
                    {
                        char short_name[128];
                        const char *team = workspace->name
                            ? workspace->name : workspace->id;
                        int use_short = weechat_config_boolean(
                            weeslack_config.short_buffer_names);
                        if (use_short)
                            snprintf(short_name, sizeof(short_name),
                                     "#%s", cname);
                        else
                            snprintf(short_name, sizeof(short_name),
                                     "%s.#%s",
                                     team ? team : "slack", cname);
                        weechat_buffer_set(ch->buffer, "short_name",
                                           short_name);
                        weechat_buffer_set(ch->buffer,
                                           "localvar_set_channel", cname);
                        weechat_printf(ch->buffer,
                                        "%schannel renamed to #%s%s",
                                        weechat_prefix("network"),
                                        cname,
                                        weechat_color("reset"));
                    }
                }
            }
        }
        return;
    }

    if (strcmp(type, "channel_archive") == 0 ||
        strcmp(type, "group_archive") == 0 ||
        strcmp(type, "channel_unarchive") == 0 ||
        strcmp(type, "group_unarchive") == 0)
    {
        struct json_object *channel_obj;
        const char *channel_id = NULL;
        int archived = (strstr(type, "unarchive") == NULL);

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (channel_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            if (ch && ch->buffer)
            {
                weechat_printf(ch->buffer,
                                "%schannel %s%s",
                                weechat_prefix("network"),
                                archived ? "archived" : "unarchived",
                                weechat_color("reset"));
                if (archived)
                    weechat_buffer_set(ch->buffer, "notify", "none");
            }
        }
        return;
    }

    /*
     * Channel lifecycle while connected (wee-slack parity):
     *  - channel_created: model only, is_member=0, no buffer
     *  - channel_joined / group_joined / mpim_joined: member + open buffer
     *  - im_created: model only; im_open opens + hotlist
     *  - im_open: open existing DM buffer (or create from id)
     */
    if (strcmp(type, "channel_created") == 0 ||
        strcmp(type, "channel_joined") == 0 ||
        strcmp(type, "group_joined") == 0 ||
        strcmp(type, "im_created") == 0 ||
        strcmp(type, "im_open") == 0 ||
        strcmp(type, "mpim_joined") == 0)
    {
        struct json_object *channel_obj = NULL;
        enum slack_channel_type ctype = SLACK_CHANNEL_TYPE_CHANNEL;
        const char *cid = NULL, *cname = NULL;
        int open_buffer = 0;
        int is_member = 0;
        int announce_created = 0;

        if (strcmp(type, "im_created") == 0 || strcmp(type, "im_open") == 0)
            ctype = SLACK_CHANNEL_TYPE_DM;
        else if (strcmp(type, "mpim_joined") == 0)
            ctype = SLACK_CHANNEL_TYPE_MPDM;
        else if (strcmp(type, "group_joined") == 0)
            ctype = SLACK_CHANNEL_TYPE_GROUP;

        if (strcmp(type, "channel_joined") == 0 ||
            strcmp(type, "group_joined") == 0 ||
            strcmp(type, "mpim_joined") == 0 ||
            strcmp(type, "im_open") == 0)
        {
            open_buffer = 1;
            is_member = 1;
        }
        else if (strcmp(type, "channel_created") == 0)
            announce_created = 1;
        else if (strcmp(type, "im_created") == 0)
            is_member = 1; /* we own the IM; open deferred to im_open */

        /* channel field may be object (joined/created) or bare id (im_open) */
        if (json_object_object_get_ex(json, "channel", &channel_obj))
        {
            if (json_object_is_type(channel_obj, json_type_string))
            {
                cid = json_object_get_string(channel_obj);
            }
            else if (json_object_is_type(channel_obj, json_type_object))
            {
                struct json_object *id_obj, *name_obj, *user_obj;
                if (json_object_object_get_ex(channel_obj, "id", &id_obj))
                    cid = json_object_get_string(id_obj);
                if (json_object_object_get_ex(channel_obj, "name", &name_obj))
                    cname = json_object_get_string(name_obj);
                if (cid)
                {
                    struct t_slack_channel *ch = slack_channel_search(cid);
                    if (!ch)
                    {
                        ch = slack_channel_new(cid,
                                               cname && cname[0] ? cname : cid,
                                               ctype);
                        if (ch)
                            slack_channel_set_workspace(ch, workspace);
                    }
                    if (ch)
                    {
                        slack_channel_update(ch, channel_obj);
                        if (ctype == SLACK_CHANNEL_TYPE_DM &&
                            json_object_object_get_ex(channel_obj, "user",
                                                      &user_obj))
                        {
                            free(ch->user_id);
                            ch->user_id = strdup(
                                json_object_get_string(user_obj));
                        }
                        ch->is_member = is_member;
                        if (open_buffer && !ch->buffer)
                            slack_buffer_new(workspace, ch);
                        if (open_buffer && ch->buffer &&
                            strcmp(type, "im_open") == 0)
                            weechat_buffer_set(ch->buffer, "hotlist", "2");
                        if (open_buffer)
                            SLACK_WS_PRINTF(
                                workspace,
                                "%sweeslack: joined %s",
                                weechat_prefix("network"),
                                ch->name ? ch->name : cid);
                        else if (announce_created)
                            SLACK_WS_PRINTF(
                                workspace,
                                "%sweeslack: channel created: %s",
                                weechat_prefix("network"),
                                ch->name ? ch->name : cid);
                    }
                    return;
                }
            }
        }

        /* im_open often only has channel id string */
        if (cid && cid[0])
        {
            struct t_slack_channel *ch = slack_channel_search(cid);
            struct json_object *user_obj;

            if (!ch)
            {
                const char *dm_name = cid;
                if (json_object_object_get_ex(json, "user", &user_obj))
                {
                    const char *peer = json_object_get_string(user_obj);
                    struct t_slack_user *u = peer ? slack_user_search(peer)
                                                 : NULL;
                    if (u)
                        dm_name = slack_user_best_name(u);
                }
                ch = slack_channel_new(cid, dm_name, ctype);
                if (ch)
                    slack_channel_set_workspace(ch, workspace);
                if (ch &&
                    json_object_object_get_ex(json, "user", &user_obj))
                {
                    free(ch->user_id);
                    ch->user_id = strdup(json_object_get_string(user_obj));
                }
            }
            if (ch)
            {
                ch->is_member = is_member;
                if (open_buffer && !ch->buffer)
                    slack_buffer_new(workspace, ch);
                if (open_buffer && ch->buffer &&
                    strcmp(type, "im_open") == 0)
                    weechat_buffer_set(ch->buffer, "hotlist", "2");
            }
        }
        return;
    }

    if (strcmp(type, "team_join") == 0)
    {
        struct json_object *user_obj;
        if (json_object_object_get_ex(json, "user", &user_obj))
        {
            struct json_object *id_obj, *name_obj;
            const char *uid = NULL, *uname = NULL;
            if (json_object_object_get_ex(user_obj, "id", &id_obj))
                uid = json_object_get_string(id_obj);
            if (json_object_object_get_ex(user_obj, "name", &name_obj))
                uname = json_object_get_string(name_obj);
            if (uid)
            {
                struct t_slack_user *u = slack_user_search(uid);
                if (!u)
                    u = slack_user_new(uid, uname && uname[0] ? uname : uid,
                                      workspace);
                if (u)
                    slack_user_update(u, user_obj);
                SLACK_WS_PRINTF(workspace,
                                "%sweeslack: %s joined the team",
                                weechat_prefix("network"),
                                u ? slack_user_best_name(u) : uid);
            }
        }
        return;
    }

    if (strcmp(type, "pin_added") == 0 || strcmp(type, "pin_removed") == 0)
    {
        struct json_object *channel_obj, *item_obj, *user_obj;
        const char *channel_id = NULL;
        const char *user_id = NULL;
        const char *item_ts = NULL;
        int added = (strcmp(type, "pin_added") == 0);

        if (json_object_object_get_ex(json, "channel_id", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (!channel_id &&
            json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (json_object_object_get_ex(json, "user", &user_obj))
            user_id = json_object_get_string(user_obj);
        if (json_object_object_get_ex(json, "item", &item_obj))
        {
            struct json_object *msg_obj, *ts_obj;
            if (json_object_object_get_ex(item_obj, "message", &msg_obj) &&
                json_object_object_get_ex(msg_obj, "ts", &ts_obj))
                item_ts = json_object_get_string(ts_obj);
            else if (json_object_object_get_ex(item_obj, "ts", &ts_obj))
                item_ts = json_object_get_string(ts_obj);
        }

        if (channel_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            struct t_slack_user *u = user_id ? slack_user_search(user_id) : NULL;
            const char *who = u ? slack_user_best_name(u)
                : (user_id ? user_id : "?");
            if (ch && ch->buffer)
            {
                weechat_printf(ch->buffer,
                                "%s%s pin by %s%s%s",
                                weechat_prefix("network"),
                                added ? "pinned" : "unpinned",
                                who,
                                item_ts ? " ts=" : "",
                                item_ts ? item_ts : "");
            }
        }
        return;
    }

    if (strcmp(type, "channel_left") == 0 ||
        strcmp(type, "group_left") == 0 ||
        strcmp(type, "im_close") == 0 ||
        strcmp(type, "mpim_close") == 0)
    {
        struct json_object *channel_obj;
        const char *channel_id = NULL;

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (channel_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            if (ch)
            {
                ch->is_member = 0;
                if (ch->buffer)
                {
                    weechat_printf(ch->buffer,
                                    "%sleft this conversation%s",
                                    weechat_prefix("network"),
                                    weechat_color("reset"));
                    weechat_buffer_set(ch->buffer, "notify", "none");
                }
            }
        }
        return;
    }

    if (strcmp(type, "channel_deleted") == 0 ||
        strcmp(type, "group_deleted") == 0)
    {
        struct json_object *channel_obj;
        const char *channel_id = NULL;

        if (json_object_object_get_ex(json, "channel", &channel_obj))
            channel_id = json_object_get_string(channel_obj);
        if (channel_id)
        {
            struct t_slack_channel *ch = slack_channel_search(channel_id);
            if (ch && ch->buffer)
            {
                weechat_printf(ch->buffer,
                                "%schannel deleted on Slack%s",
                                weechat_prefix("error"),
                                weechat_color("reset"));
                weechat_buffer_set(ch->buffer, "notify", "none");
            }
        }
        return;
    }

    if (strcmp(type, "dnd_updated") == 0 ||
        strcmp(type, "dnd_updated_user") == 0)
    {
        struct json_object *user_obj, *dnd_obj;
        const char *user_id = NULL;
        int dnd = 0;

        if (json_object_object_get_ex(json, "user", &user_obj))
            user_id = json_object_get_string(user_obj);
        if (json_object_object_get_ex(json, "dnd_status", &dnd_obj))
        {
            struct json_object *en;
            if (json_object_object_get_ex(dnd_obj, "dnd_enabled", &en))
                dnd = json_object_get_boolean(en);
        }
        if (user_id && workspace->my_user_id &&
            strcmp(user_id, workspace->my_user_id) == 0)
        {
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: Do Not Disturb %s",
                            weechat_prefix("network"),
                            dnd ? "enabled" : "disabled");
        }
        return;
    }
}

void
slack_event_handle_message(struct t_weeslack_workspace *workspace,
                            struct t_slack_channel *channel,
                            struct json_object *json,
                            int history)
{
    if (!workspace || !json)
        return;

    slack_event_process_message(workspace, channel, json, history);
}

void
slack_event_handle_reaction(struct t_weeslack_workspace *workspace,
                             struct json_object *json)
{
    (void) workspace;

    struct json_object *item_obj;
    if (!json_object_object_get_ex(json, "item", &item_obj))
        return;

    struct json_object *channel_obj, *ts_obj;
    const char *channel_id = NULL;
    const char *ts_str = NULL;

    if (json_object_object_get_ex(item_obj, "channel", &channel_obj))
        channel_id = json_object_get_string(channel_obj);

    if (json_object_object_get_ex(item_obj, "ts", &ts_obj))
        ts_str = json_object_get_string(ts_obj);

    if (!channel_id || !ts_str)
        return;

    struct t_slack_channel *channel = slack_channel_search(channel_id);
    if (!channel || !channel->buffer)
        return;

    SlackTS ts = slack_ts_new(ts_str);
    struct t_slack_message *msg = slack_message_search(channel->messages, ts);

    struct json_object *name_obj, *user_obj;
    const char *reaction_name = "";
    const char *reaction_user_id = "";
    const char *who = "?";
    int removed = 0;

    if (json_object_object_get_ex(json, "reaction", &name_obj))
        reaction_name = json_object_get_string(name_obj);

    if (json_object_object_get_ex(json, "user", &user_obj))
        reaction_user_id = json_object_get_string(user_obj);

    if (reaction_user_id && reaction_user_id[0])
    {
        struct t_slack_user *u = slack_user_search(reaction_user_id);
        who = u ? slack_user_best_name(u) : reaction_user_id;
    }

    struct json_object *type_obj;
    const char *type_str = "";
    if (json_object_object_get_ex(json, "type", &type_obj))
        type_str = json_object_get_string(type_obj);

    removed = (type_str && strcmp(type_str, "reaction_removed") == 0);

    /* Maintain reaction list on the message model (item is not a message JSON). */
    if (msg && reaction_name && reaction_name[0] &&
        reaction_user_id && reaction_user_id[0])
    {
        if (removed)
            slack_message_reaction_remove(msg, reaction_name, reaction_user_id);
        else
            slack_message_reaction_add(msg, reaction_name, reaction_user_id);
        /* In-place suffix update like wee-slack change_message */
        if (slack_event_rewrite_message_line(workspace, channel, msg))
            return;
    }

    /* Fallback notice if the original line was not found (scrolled off / no history) */
    weechat_printf_date_tags(
        channel->buffer,
        ts.sec,
        "no_highlight,notify_none,slack_reaction",
        "%s%s:%s: by %s%s",
        weechat_color("blue"),
        removed ? "-" : "+",
        reaction_name,
        who,
        weechat_color("reset"));
}

/* ============================================================
 * Markdown / Slack formatting
 * ============================================================ */

/* Capacity-tracked append for render_formatting (no sprintf). */
static int
slack_fmt_append(char *dst, size_t *pos, size_t cap, const char *fmt, ...)
{
    va_list ap;
    int n;
    size_t rem;

    if (!dst || !pos || *pos >= cap)
        return -1;
    rem = cap - *pos;
    va_start(ap, fmt);
    n = vsnprintf(dst + *pos, rem, fmt, ap);
    va_end(ap);
    if (n < 0)
        return -1;
    if ((size_t)n >= rem)
    {
        *pos = cap - 1;
        return -1;
    }
    *pos += (size_t)n;
    return 0;
}

static char *
slack_event_render_formatting(const char *text)
{
    size_t len, cap, pos;
    char *result;
    const char *src;

    if (!text)
        return strdup("");

    len = strlen(text);
    /* color codes expand the string; leave headroom */
    cap = len * 6 + 64;
    result = malloc(cap);
    if (!result)
        return strdup(text);

    pos = 0;
    result[0] = '\0';
    src = text;

    while (*src && pos + 8 < cap)
    {
        /* code block ```...``` */
        if (src[0] == '`' && src[1] == '`' && src[2] == '`')
        {
            const char *end = strstr(src + 3, "```");
            if (end)
            {
                slack_fmt_append(result, &pos, cap, "%s`%.*s`%s",
                                 weechat_color("green"),
                                 (int)(end - (src + 3)), src + 3,
                                 weechat_color("reset"));
                src = end + 3;
                continue;
            }
        }

        /* inline code `...` */
        if (src[0] == '`' && src[1] != '`')
        {
            const char *end = strchr(src + 1, '`');
            if (end)
            {
                slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                 weechat_color("green"),
                                 (int)(end - (src + 1)), src + 1,
                                 weechat_color("reset"));
                src = end + 1;
                continue;
            }
        }

        /* strikethrough ~...~ */
        if (src[0] == '~')
        {
            const char *end = strchr(src + 1, '~');
            if (end)
            {
                const char *style = weechat_config_string(
                    weeslack_config.render_strikethrough_as);
                /* "weechat" / empty → red; "irc" → lightred (common IRC map);
                 * any other value is treated as a WeeChat color/attr name. */
                if (!style || !style[0] || strcmp(style, "weechat") == 0)
                    style = "red";
                else if (strcmp(style, "irc") == 0)
                    style = "lightred";
                slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                 weechat_color(style),
                                 (int)(end - (src + 1)), src + 1,
                                 weechat_color("reset"));
                src = end + 1;
                continue;
            }
        }

        /* bold *...*  (but not **, not inside words) */
        if (src[0] == '*' && src[1] != '*' && src[1] != ' ')
        {
            const char *end = strchr(src + 1, '*');
            if (end && end > src + 1)
            {
                const char *style = weechat_config_string(
                    weeslack_config.render_bold_as);
                if (!style || !style[0] || strcmp(style, "bold") == 0)
                    style = "bold";
                slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                 weechat_color(style),
                                 (int)(end - (src + 1)), src + 1,
                                 weechat_color("reset"));
                src = end + 1;
                continue;
            }
        }

        /* italic _word_ only when delimiters sit on word boundaries
         * (avoids breaking :slightly_smiling_face: shortcodes) */
        if (src[0] == '_' && src[1] != '_' && src[1] != ' ' &&
            (src == text || src[-1] == ' ' || src[-1] == '\t' || src[-1] == '\n'))
        {
            const char *end = strchr(src + 1, '_');
            if (end && end > src + 1 &&
                (end[1] == '\0' || end[1] == ' ' || end[1] == '\t' ||
                 end[1] == '\n' || end[1] == ',' || end[1] == '.'))
            {
                const char *style = weechat_config_string(
                    weeslack_config.render_italic_as);
                if (!style || !style[0] || strcmp(style, "italic") == 0)
                    style = "italic";
                slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                 weechat_color(style),
                                 (int)(end - (src + 1)), src + 1,
                                 weechat_color("reset"));
                src = end + 1;
                continue;
            }
        }

        /* channel link <#C1234|channel-name> */
        if (src[0] == '<' && src[1] == '#')
        {
            const char *end = strchr(src + 2, '>');
            if (end)
            {
                const char *pipe = memchr(src + 2, '|', end - (src + 2));
                int ignore_alt = weechat_config_boolean(
                    weeslack_config.unfurl_ignore_alt_text);

                if (pipe && !ignore_alt)
                {
                    slack_fmt_append(result, &pos, cap, "%s#%.*s%s",
                                     weechat_color("cyan"),
                                     (int)(end - pipe - 1), pipe + 1,
                                     weechat_color("reset"));
                }
                else
                {
                    const char *id_end = pipe ? pipe : end;
                    slack_fmt_append(result, &pos, cap, "%s#%.*s%s",
                                     weechat_color("cyan"),
                                     (int)(id_end - (src + 2)), src + 2,
                                     weechat_color("reset"));
                }
                src = end + 1;
                continue;
            }
        }

        /* URL <http...> or <http...|text> (unfurl_* options) */
        if (src[0] == '<')
        {
            const char *end = strchr(src + 1, '>');
            if (end && (src[1] == 'h' || src[1] == 'm'))
            {
                const char *pipe = memchr(src + 1, '|', end - (src + 1));
                const char *mode = weechat_config_string(
                    weeslack_config.unfurl_auto_link_display);
                int ignore_alt = weechat_config_boolean(
                    weeslack_config.unfurl_ignore_alt_text);

                if (!mode || !mode[0])
                    mode = "both";

                if (pipe && !ignore_alt)
                {
                    int url_len = (int)(pipe - (src + 1));
                    int lab_len = (int)(end - pipe - 1);
                    const char *url = src + 1;
                    const char *lab = pipe + 1;
                    /* "text"/"url" only when label equals bare host path-ish */
                    int same = 0;

                    if (lab_len > 0 && url_len >= lab_len)
                    {
                        /* label matches full URL or URL without scheme:// */
                        if (url_len == lab_len &&
                            strncmp(url, lab, (size_t)lab_len) == 0)
                            same = 1;
                        else
                        {
                            const char *bare = strstr(url, "://");
                            if (bare)
                            {
                                bare += 3;
                                if ((int)strlen(bare) == lab_len &&
                                    strncmp(bare, lab, (size_t)lab_len) == 0)
                                    same = 1;
                            }
                        }
                    }

                    if (same && strcmp(mode, "text") == 0)
                        slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                         weechat_color("cyan"),
                                         lab_len, lab,
                                         weechat_color("reset"));
                    else if (same && strcmp(mode, "url") == 0)
                        slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                         weechat_color("cyan"),
                                         url_len, url,
                                         weechat_color("reset"));
                    else if (strcmp(mode, "url") == 0 && same)
                        slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                         weechat_color("cyan"),
                                         url_len, url,
                                         weechat_color("reset"));
                    else if (same && strcmp(mode, "both") == 0)
                        /* auto-link: still one side is enough when identical */
                        slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                         weechat_color("cyan"),
                                         lab_len, lab,
                                         weechat_color("reset"));
                    else
                        /* distinct label: url (label) unless mode=text */
                        if (strcmp(mode, "text") == 0)
                            slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                             weechat_color("cyan"),
                                             lab_len, lab,
                                             weechat_color("reset"));
                        else if (strcmp(mode, "url") == 0)
                            slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                             weechat_color("cyan"),
                                             url_len, url,
                                             weechat_color("reset"));
                        else
                            slack_fmt_append(result, &pos, cap,
                                             "%s%.*s%s (%.*s)",
                                             weechat_color("cyan"),
                                             url_len, url,
                                             weechat_color("reset"),
                                             lab_len, lab);
                }
                else
                {
                    /* no label, or ignore alt → show URL only */
                    const char *u_end = pipe ? pipe : end;
                    slack_fmt_append(result, &pos, cap, "%s%.*s%s",
                                     weechat_color("cyan"),
                                     (int)(u_end - (src + 1)), src + 1,
                                     weechat_color("reset"));
                }
                src = end + 1;
                continue;
            }
        }

        /* blockquote: > text at line start */
        if (src[0] == '>' &&
            (src == text || src[-1] == '\n') &&
            (src[1] == ' ' || src[1] == '>'))
        {
            const char *line_end = strchr(src, '\n');
            size_t qlen = line_end ? (size_t)(line_end - src) : strlen(src);
            const char *body = src;
            /* skip leading > and spaces */
            while (*body == '>' || *body == ' ')
                body++;
            slack_fmt_append(result, &pos, cap, "%s│ %.*s%s",
                             weechat_color("lightblue"),
                             (int)(src + qlen - body), body,
                             weechat_color("reset"));
            src += qlen;
            continue;
        }

        result[pos++] = *src++;
        result[pos] = '\0';
    }
    result[pos] = '\0';

    return result;
}

/* ============================================================
 * File / attachment display
 * ============================================================ */

static void
slack_format_bytes(char *buf, size_t buf_size, long size)
{
    if (size < 0)
        size = 0;
    if (size < 1024)
        snprintf(buf, buf_size, "%ld B", size);
    else if (size < 1024 * 1024)
        snprintf(buf, buf_size, "%.1f KB", size / 1024.0);
    else if (size < 1024L * 1024 * 1024)
        snprintf(buf, buf_size, "%.1f MB", size / (1024.0 * 1024.0));
    else
        snprintf(buf, buf_size, "%.1f GB", size / (1024.0 * 1024.0 * 1024.0));
}

static char *
slack_event_format_files(struct json_object *msg_json)
{
    struct json_object *files_obj = NULL;
    struct json_object *single_wrap = NULL;
    int shown = 0;
    int count;
    int free_wrap = 0;

    if (!msg_json)
        return NULL;

    /*
     * Modern messages: "files": [ {...}, ... ]
     * RTM file_share (common for uploads): single "file": { ... }
     */
    if (json_object_object_get_ex(msg_json, "files", &files_obj) &&
        json_object_is_type(files_obj, json_type_array))
    {
        /* use as-is */
    }
    else if (json_object_object_get_ex(msg_json, "file", &files_obj) &&
             json_object_is_type(files_obj, json_type_object))
    {
        single_wrap = json_object_new_array();
        if (!single_wrap)
            return NULL;
        /* array_add takes a reference; keep original via get */
        json_object_array_add(single_wrap, json_object_get(files_obj));
        files_obj = single_wrap;
        free_wrap = 1;
    }
    else
        return NULL;

    count = json_object_array_length(files_obj);
    if (count == 0)
    {
        if (free_wrap)
            json_object_put(single_wrap);
        return NULL;
    }
    /* estimate buffer size (title + url + metadata) */
    size_t buf_size = (size_t)count * 384 + 64;
    char *result = malloc(buf_size);
    if (!result)
    {
        if (free_wrap)
            json_object_put(single_wrap);
        return NULL;
    }

    result[0] = '\0';
    size_t pos = 0;

    for (int i = 0; i < count; i++)
    {
        struct json_object *f = json_object_array_get_idx(files_obj, i);
        struct json_object *mode_obj, *obj;
        const char *title = NULL;
        const char *name = NULL;
        const char *url = NULL;
        const char *filetype = "";
        const char *mimetype = "";
        long size = 0;
        char size_buf[32];
        const char *label;
        int written;

        if (json_object_object_get_ex(f, "mode", &mode_obj))
        {
            if (strcmp(json_object_get_string(mode_obj), "tombstone") == 0)
                continue;
        }

        if (json_object_object_get_ex(f, "title", &obj))
            title = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "name", &obj))
            name = json_object_get_string(obj);
        /* prefer downloadable private URL when present */
        if (json_object_object_get_ex(f, "url_private_download", &obj))
            url = json_object_get_string(obj);
        if ((!url || !url[0]) &&
            json_object_object_get_ex(f, "url_private", &obj))
            url = json_object_get_string(obj);
        if ((!url || !url[0]) &&
            json_object_object_get_ex(f, "permalink", &obj))
            url = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "filetype", &obj))
            filetype = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "mimetype", &obj))
            mimetype = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "size", &obj))
            size = json_object_get_int64(obj);

        label = (title && title[0]) ? title
            : ((name && name[0]) ? name : "file");
        slack_format_bytes(size_buf, sizeof(size_buf), size);

        if (pos >= buf_size - 1)
            break;

        written = snprintf(
            result + pos, buf_size - pos,
            "%s%s[file]%s %s (%s%s%s%s%s) %s%s",
            shown > 0 ? " | " : "",
            weechat_color("blue"),
            weechat_color("reset"),
            label,
            filetype && filetype[0] ? filetype : "bin",
            (mimetype && mimetype[0]) ? ", " : "",
            (mimetype && mimetype[0]) ? mimetype : "",
            size > 0 ? ", " : "",
            size > 0 ? size_buf : "",
            (url && url[0]) ? url : "",
            weechat_color("reset"));
        if (written > 0)
            pos += (size_t)written < buf_size - pos
                ? (size_t)written : (buf_size - pos - 1);
        shown++;
    }

    if (free_wrap)
        json_object_put(single_wrap);

    if (shown == 0)
    {
        free(result);
        return NULL;
    }
    return result;
}

static char *
slack_event_format_attachments(struct json_object *msg_json)
{
    struct json_object *att_obj;
    int count;
    size_t buf_size, pos;
    char *result;
    int shown = 0;
    int link_previews;

    int color_mode;

    if (!json_object_object_get_ex(msg_json, "attachments", &att_obj))
        return NULL;

    count = json_object_array_length(att_obj);
    if (count == 0)
        return NULL;

    /* 0=none 1=prefix 2=all */
    color_mode = weechat_config_integer(weeslack_config.colorize_attachments);
    if (color_mode < 0)
        color_mode = 1;

    link_previews = weechat_config_boolean(weeslack_config.link_previews);

    buf_size = (size_t)count * 512;
    result = malloc(buf_size);
    if (!result)
        return NULL;

    result[0] = '\0';
    pos = 0;

    for (int i = 0; i < count; i++)
    {
        struct json_object *att = json_object_array_get_idx(att_obj, i);
        struct json_object *obj;

        const char *title = "";
        const char *title_link = "";
        const char *text = "";
        const char *pretext = "";
        const char *author = "";
        int is_link_preview = 0;
        int written = 0;

        if (!att)
            continue;

        /* Skip URL unfurls when link_previews is off */
        if (!link_previews)
        {
            if (json_object_object_get_ex(att, "from_url", &obj) ||
                json_object_object_get_ex(att, "original_url", &obj) ||
                json_object_object_get_ex(att, "service_url", &obj))
                is_link_preview = 1;
            if (is_link_preview)
                continue;
        }

        if (json_object_object_get_ex(att, "title", &obj))
            title = json_object_get_string(obj);
        if (json_object_object_get_ex(att, "title_link", &obj))
            title_link = json_object_get_string(obj);
        if (json_object_object_get_ex(att, "text", &obj))
            text = json_object_get_string(obj);
        if (json_object_object_get_ex(att, "pretext", &obj))
            pretext = json_object_get_string(obj);
        if (json_object_object_get_ex(att, "author_name", &obj))
            author = json_object_get_string(obj);
        if (!title)
            title = "";
        if (!title_link)
            title_link = "";
        if (!text)
            text = "";
        if (!pretext)
            pretext = "";
        if (!author)
            author = "";

        if (pos < buf_size - 1)
        {
            const char *c_on = "";
            const char *c_off = "";

            if (color_mode == 2)
            {
                c_on = weechat_color("darkgray");
                c_off = weechat_color("reset");
            }
            else if (color_mode == 1)
            {
                c_on = weechat_color("darkgray");
                c_off = weechat_color("reset");
            }
            /* color_mode 0: plain */

            if (pretext[0])
                written = snprintf(result + pos, buf_size - pos,
                                   "%s%s%s%s",
                                   shown > 0 ? "\n" : "",
                                   c_on, pretext, c_off);
            else if (title[0] && title_link[0])
                written = snprintf(result + pos, buf_size - pos,
                                   "%s%s%s%s%s: %s%s",
                                   shown > 0 ? "\n" : "",
                                   c_on,
                                   author[0] ? author : "",
                                   author[0] ? ": " : "",
                                   title, title_link,
                                   c_off);
            else if (title[0])
                written = snprintf(result + pos, buf_size - pos,
                                   "%s%s%s%s%s%s",
                                   shown > 0 ? "\n" : "",
                                   c_on,
                                   author[0] ? author : "",
                                   author[0] ? ": " : "",
                                   title, c_off);
            else if (text[0])
                written = snprintf(result + pos, buf_size - pos,
                                   "%s%s%s%s",
                                   shown > 0 ? "\n" : "",
                                   color_mode == 2 ? c_on : "",
                                   text,
                                   color_mode == 2 ? c_off : "");

            if (written > 0)
            {
                pos += (size_t)written < buf_size - pos ? (size_t)written : 0;
                shown++;
            }
        }
    }

    if (shown == 0)
    {
        free(result);
        return NULL;
    }

    return result;
}

/* ============================================================
 * Mention highlighting
 * ============================================================ */

char *
slack_event_format_mentions(struct t_weeslack_workspace *workspace,
                             const char *text,
                             struct t_slack_channel *channel)
{
    (void) workspace;
    (void) channel;

    if (!text)
        return strdup("");

    /* Highlight <@U…>, <!here>, <!channel>, <!everyone>, <!subteam^S…|name>,
     * and plain @here/@channel/@everyone text. */
    size_t len = strlen(text);
    char *result = malloc(len * 4 + 64);
    if (!result)
        return strdup(text);

    const char *src = text;
    char *dst = result;
    char *dst_end = result + len * 4 + 63;

    while (*src && dst + 32 < dst_end)
    {
        if (src[0] == '<' && src[1] == '@')
        {
            /* user mention like <@U12345> or <@U12345|label> */
            const char *end = strchr(src + 2, '>');
            if (end)
            {
                size_t id_len = end - (src + 2);
                char user_id[64];
                const char *bar;
                if (id_len < sizeof(user_id))
                {
                    memcpy(user_id, src + 2, id_len);
                    user_id[id_len] = '\0';
                    bar = strchr(user_id, '|');
                    if (bar)
                        *((char *)bar) = '\0';

                    struct t_slack_user *user = slack_user_search(user_id);
                    const char *name = user
                        ? (user->display_name && user->display_name[0]
                           ? user->display_name : user->name)
                        : (bar ? bar + 1 : user_id);
                    const char *color = user ? slack_user_get_color(user) : "default";

                    dst += snprintf(dst, (size_t)(dst_end - dst), "%s@%s%s",
                                    weechat_color(color),
                                    name,
                                    weechat_color("reset"));
                    src = end + 1;
                    continue;
                }
            }
        }

        /* Slack special mentions: <!here> <!channel> <!everyone>
         * and <!subteam^S123|handle> */
        if (src[0] == '<' && src[1] == '!')
        {
            const char *end = strchr(src + 2, '>');
            if (end)
            {
                const char *body = src + 2;
                size_t blen = (size_t)(end - body);
                const char *label = "mention";
                char label_buf[128];

                if (blen == 4 && memcmp(body, "here", 4) == 0)
                    label = "here";
                else if (blen == 7 && memcmp(body, "channel", 7) == 0)
                    label = "channel";
                else if (blen == 8 && memcmp(body, "everyone", 8) == 0)
                    label = "everyone";
                else if (blen > 8 && memcmp(body, "subteam^", 8) == 0)
                {
                    const char *bar = memchr(body, '|', blen);
                    const char *sid = body + 8;
                    size_t sid_len;
                    char sub_id[64];
                    struct t_slack_subteam *st;

                    if (bar)
                    {
                        size_t l_len = (size_t)(end - (bar + 1));
                        if (l_len >= sizeof(label_buf))
                            l_len = sizeof(label_buf) - 1;
                        memcpy(label_buf, bar + 1, l_len);
                        label_buf[l_len] = '\0';
                        label = label_buf;
                        sid_len = (size_t)(bar - sid);
                    }
                    else
                    {
                        sid_len = blen - 8;
                        label = label_buf;
                        label_buf[0] = '\0';
                    }
                    if (sid_len >= sizeof(sub_id))
                        sid_len = sizeof(sub_id) - 1;
                    memcpy(sub_id, sid, sid_len);
                    sub_id[sid_len] = '\0';
                    st = slack_subteam_search(sub_id);
                    if (st && st->name && st->name[0] && !label_buf[0])
                        label = st->name;
                    else if (!label[0])
                        label = sub_id;
                }
                else
                {
                    /* unknown special — strip brackets */
                    size_t copy = blen < sizeof(label_buf) - 1 ? blen : sizeof(label_buf) - 1;
                    memcpy(label_buf, body, copy);
                    label_buf[copy] = '\0';
                    label = label_buf;
                }

                dst += snprintf(dst, (size_t)(dst_end - dst), "%s@%s%s",
                                weechat_color("yellow"),
                                label,
                                weechat_color("reset"));
                src = end + 1;
                continue;
            }
        }

        /* @here / @channel / @everyone */
        if (src[0] == '@')
        {
            size_t remaining = strlen(src);
            if (remaining >= 5 && memcmp(src, "@here", 5) == 0 &&
                (src[5] == '\0' || src[5] == ' ' || src[5] == ','))
            {
                dst += snprintf(dst, (size_t)(dst_end - dst), "%s@here%s",
                                weechat_color("yellow"),
                                weechat_color("reset"));
                src += 5;
                continue;
            }
            if (remaining >= 8 && memcmp(src, "@channel", 8) == 0 &&
                (src[8] == '\0' || src[8] == ' ' || src[8] == ','))
            {
                dst += snprintf(dst, (size_t)(dst_end - dst), "%s@channel%s",
                                weechat_color("yellow"),
                                weechat_color("reset"));
                src += 8;
                continue;
            }
            if (remaining >= 9 && memcmp(src, "@everyone", 9) == 0 &&
                (src[9] == '\0' || src[9] == ' ' || src[9] == ','))
            {
                dst += snprintf(dst, (size_t)(dst_end - dst), "%s@everyone%s",
                                weechat_color("yellow"),
                                weechat_color("reset"));
                src += 9;
                continue;
            }
        }

        /* emoji shortcodes :name: */
        if (src[0] == ':')
        {
            const char *end = strchr(src + 1, ':');
            if (end && (end - src) < 32)
            {
                /* skip emoji shortcodes for now (just display raw) */
                size_t n = (size_t)(end - src + 1);
                if (dst + n >= dst_end)
                    break;
                memcpy(dst, src, n);
                dst += n;
                src = end + 1;
                continue;
            }
        }

        *dst++ = *src++;
    }
    *dst = '\0';

    return result;
}

/* ============================================================
 * History fetch — uses global HTTP slow queue (wee-slack model)
 * ============================================================ */

/* After mass buffer create, ignore buffer_switch history storms. */
static time_t g_bootstrap_quiet_until = 0;

/* Defined with fetch_history; used by background timer below. */
static void slack_event_fetch_history_background(
    struct t_weeslack_workspace *workspace,
    struct t_slack_channel *channel);

/*
 * After mass buffer create, buffer_switch storms must not fetch history.
 * Quiet-end: at most text history for the *current* buffer (no downloads).
 */
static struct t_hook *g_bootstrap_quiet_end_hook = NULL;

static int
slack_event_bootstrap_quiet_end_cb(const void *pointer, void *data,
                                    int remaining_calls)
{
    struct t_gui_buffer *cur;
    struct t_slack_buffer *sbuf;

    (void)pointer;
    (void)data;
    (void)remaining_calls;
    g_bootstrap_quiet_end_hook = NULL;

    cur = weechat_current_buffer();
    sbuf = cur ? slack_buffer_search(cur) : NULL;
    /* fetch_history itself defers paint off this timer tick. */
    if (sbuf && sbuf->workspace && sbuf->workspace->connected &&
        sbuf->channel && sbuf->channel->history_state == 0)
        slack_event_fetch_history(sbuf->workspace, sbuf->channel);
    return WEECHAT_RC_OK;
}

void
slack_event_bootstrap_quiet(int seconds)
{
    time_t until = time(NULL) + (seconds > 0 ? seconds : 5);
    int ms;

    if (until > g_bootstrap_quiet_until)
        g_bootstrap_quiet_until = until;

    if (g_bootstrap_quiet_end_hook)
    {
        weechat_unhook(g_bootstrap_quiet_end_hook);
        g_bootstrap_quiet_end_hook = NULL;
    }
    ms = (int)((g_bootstrap_quiet_until - time(NULL)) * 1000);
    if (ms < 100)
        ms = 100;
    g_bootstrap_quiet_end_hook = weechat_hook_timer(
        ms, 0, 1, &slack_event_bootstrap_quiet_end_cb, NULL, NULL);
}

int
slack_event_in_bootstrap_quiet(void)
{
    return time(NULL) < g_bootstrap_quiet_until;
}

void
slack_event_bootstrap_quiet_cancel(void)
{
    if (g_bootstrap_quiet_end_hook)
    {
        weechat_unhook(g_bootstrap_quiet_end_hook);
        g_bootstrap_quiet_end_hook = NULL;
    }
    g_bootstrap_quiet_until = 0;
}

/*
 * Background history: ONE channel at a time after a short settle delay.
 * (Dumping every channel into the slow queue right after bootstrap was what
 * earned Retry-After 60s — pacing is the fix, not a long UX wait.)
 */
enum
{
    SLACK_BG_HIST_INITIAL_MS = 10000, /* after channels.list + quiet */
    SLACK_BG_HIST_TICK_MS    = 3000   /* between channels */
};

static int slack_event_background_history_tick(const void *pointer, void *data,
                                                int remaining_calls);

/* One-shot: arm the recurring pace timer after INITIAL_MS. */
static int
slack_event_background_history_arm(const void *pointer, void *data,
                                    int remaining_calls)
{
    struct t_weeslack_workspace *ws = (struct t_weeslack_workspace *)pointer;

    (void)data;
    (void)remaining_calls;

    if (!ws)
        return WEECHAT_RC_ERROR;

    ws->bg_history_hook = NULL;

    if (!ws->connected ||
        !weechat_config_boolean(weeslack_config.background_load_all_history))
        return WEECHAT_RC_ERROR;

    if (slack_http_on_cooldown())
    {
        /* Try again after a bit — do not start a storm mid-cooldown. */
        ws->bg_history_hook = weechat_hook_timer(
            15000, 0, 1, &slack_event_background_history_arm, ws, NULL);
        return WEECHAT_RC_ERROR;
    }

    /* Immediate first channel, then pace. */
    slack_event_background_history_tick(ws, NULL, 0);

    if (ws->bg_history_done)
        return WEECHAT_RC_ERROR;

    ws->bg_history_hook = weechat_hook_timer(
        SLACK_BG_HIST_TICK_MS, 0, 0,
        &slack_event_background_history_tick, ws, NULL);
    return WEECHAT_RC_ERROR;
}

static int
slack_event_background_history_tick(const void *pointer, void *data,
                                     int remaining_calls)
{
    struct t_weeslack_workspace *ws = (struct t_weeslack_workspace *)pointer;
    struct t_slack_channel *ch;
    int max_ch, started = 0;
    int in_flight = 0;

    (void)data;
    (void)remaining_calls;

    if (!ws)
        return WEECHAT_RC_ERROR;

    if (!ws->connected ||
        !weechat_config_boolean(weeslack_config.background_load_all_history))
    {
        ws->bg_history_hook = NULL;
        return WEECHAT_RC_ERROR;
    }

    if (slack_http_on_cooldown())
        return WEECHAT_RC_OK;

    max_ch = weechat_config_integer(weeslack_config.background_history_max);
    if (max_ch <= 0)
        max_ch = 200;
    if (max_ch > 200)
        max_ch = 200;

    for (ch = slack_channel_list_global(); ch; ch = ch->next)
    {
        if (!ch->buffer || !ch->is_member)
            continue;
        if (ch->workspace && ch->workspace != ws)
            continue;
        if (ch->type == SLACK_CHANNEL_TYPE_THREAD)
            continue;
        if (ch->history_state != 0)
            started++;
        if (ch->history_state == 2)
            in_flight++;
    }

    if (started >= max_ch)
    {
        if (!ws->bg_history_done)
        {
            SLACK_WS_PRINTF(ws,
                            "%sweeslack: background history finished "
                            "(%d channel%s)",
                            weechat_prefix("network"), started,
                            started == 1 ? "" : "s");
            ws->bg_history_done = 1;
        }
        ws->bg_history_hook = NULL;
        return WEECHAT_RC_ERROR;
    }

    /* Wait until the previous channel's request settles. */
    if (in_flight > 0)
        return WEECHAT_RC_OK;

    for (ch = slack_channel_list_global(); ch; ch = ch->next)
    {
        if (!ch->buffer || !ch->is_member)
            continue;
        if (ch->workspace && ch->workspace != ws)
            continue;
        if (ch->type == SLACK_CHANNEL_TYPE_THREAD)
            continue;
        if (ch->history_state != 0)
            continue;

        slack_event_fetch_history_background(ws, ch);
        return WEECHAT_RC_OK;
    }

    if (!ws->bg_history_done)
    {
        SLACK_WS_PRINTF(ws,
                        "%sweeslack: background history finished "
                        "(%d channel%s)",
                        weechat_prefix("network"), started,
                        started == 1 ? "" : "s");
        ws->bg_history_done = 1;
    }
    ws->bg_history_hook = NULL;
    return WEECHAT_RC_ERROR;
}

void
slack_event_schedule_background_history(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;
    if (!weechat_config_boolean(weeslack_config.background_load_all_history))
        return;
    /* One schedule per connect (conversations.list / double-connect safe). */
    if (workspace->bg_history_scheduled)
        return;

    workspace->bg_history_scheduled = 1;
    workspace->bg_history_done = 0;
    workspace->bg_history_remaining = 0;

    if (workspace->bg_history_hook)
    {
        weechat_unhook(workspace->bg_history_hook);
        workspace->bg_history_hook = NULL;
    }

    /* Keep buffer_switch from also stampeding history during the wait. */
    slack_event_bootstrap_quiet(SLACK_BG_HIST_INITIAL_MS / 1000);

    workspace->bg_history_hook = weechat_hook_timer(
        SLACK_BG_HIST_INITIAL_MS, 0, 1,
        &slack_event_background_history_arm, workspace, NULL);
}

/* History: multi-page on the slow queue. Page size from history_fetch_count;
 * lazy focus uses look.history_max_pages (default 1); /loadhistory digs deeper. */
enum
{
    SLACK_HISTORY_PAGE_SIZE         = 200,
    SLACK_HISTORY_MAX_PAGES_DEFAULT = 1,
    /* Explicit /cslack loadhistory: at least this many pages (slow queue). */
    SLACK_HISTORY_FORCE_MIN_PAGES   = 10,
    SLACK_HISTORY_MAX_PAGES_SOFT    = 20,
    SLACK_MEMBERS_PAGE_SIZE         = 200,
    SLACK_MEMBERS_MAX_PAGES_DEFAULT = 3,
    SLACK_MEMBERS_MAX_PAGES_SOFT    = 500,
    SLACK_MEMBERS_UNLIMITED_PAGES   = 1000000,
    SLACK_MEMBERS_MAX_USERINFO      = 40,
    SLACK_USERS_MAX_PAGES           = 10
};

static_assert(SLACK_HISTORY_PAGE_SIZE > 0, "history page size");
static_assert(SLACK_MEMBERS_PAGE_SIZE > 0, "members page size");
static_assert(SLACK_HISTORY_MAX_PAGES_SOFT >= SLACK_HISTORY_MAX_PAGES_DEFAULT,
              "history soft max covers default");
static_assert(SLACK_MEMBERS_MAX_PAGES_SOFT >= SLACK_MEMBERS_MAX_PAGES_DEFAULT,
              "members soft max covers default");
static_assert(SLACK_MEMBERS_UNLIMITED_PAGES > SLACK_MEMBERS_MAX_PAGES_SOFT,
              "unlimited sentinel must exceed soft max");

static int
slack_event_members_max_pages(void)
{
    int n = weechat_config_integer(weeslack_config.members_max_pages);

    /* 0 = unlimited (paginate until Slack returns no cursor; still slow queue). */
    if (n == 0)
        return SLACK_MEMBERS_UNLIMITED_PAGES;
    if (n < 0)
        return SLACK_MEMBERS_MAX_PAGES_DEFAULT;
    if (n > SLACK_MEMBERS_MAX_PAGES_SOFT)
        return SLACK_MEMBERS_MAX_PAGES_SOFT;
    return n;
}

static int
slack_event_history_max_pages(void)
{
    int n = weechat_config_integer(weeslack_config.history_max_pages);
    if (n < 1)
        return SLACK_HISTORY_MAX_PAGES_DEFAULT;
    if (n > SLACK_HISTORY_MAX_PAGES_SOFT)
        return SLACK_HISTORY_MAX_PAGES_SOFT;
    return n;
}

/* 0 = no time cap. Default 3 days. */
static int
slack_event_history_catchup_max_days(void)
{
    int n;

    if (!weeslack_config.history_catchup_max_days)
        return 3;
    n = weechat_config_integer(weeslack_config.history_catchup_max_days);
    if (n < 0)
        return 3;
    if (n > 30)
        return 30;
    return n;
}

/* Slack ts for now minus catch-up day cap. Returns 1 if out is filled. */
static int
slack_event_history_oldest_floor(char *out, size_t out_size)
{
    int days;
    time_t t;
    SlackTS ts;
    char *s;

    if (!out || out_size < 8)
        return 0;
    out[0] = '\0';
    days = slack_event_history_catchup_max_days();
    if (days <= 0)
        return 0;
    t = time(NULL) - (time_t)days * 86400;
    if (t < 1)
        t = 1;
    ts = slack_ts_from_time(t);
    s = slack_ts_to_string(ts);
    if (!s)
        return 0;
    snprintf(out, out_size, "%s", s);
    free(s);
    return out[0] ? 1 : 0;
}

/*
 * Catch-up oldest = max(cache tip, now - N days). If tip is missing or older
 * than the floor, use the floor so hello never crawls weeks of backlog.
 */
/* Channels: day-cap. DMs/MPDMs: last N messages regardless of age
 * (sparse chats would otherwise paint empty after a 3-day filter). */
static int
slack_event_history_use_day_cap(struct t_slack_channel *channel)
{
    if (!channel)
        return 1;
    if (channel->type == SLACK_CHANNEL_TYPE_DM ||
        channel->type == SLACK_CHANNEL_TYPE_MPDM)
        return 0;
    return 1;
}

static const char *
slack_event_history_clamp_oldest(const char *oldest,
                                 char *floor_buf, size_t floor_size)
{
    if (!slack_event_history_oldest_floor(floor_buf, floor_size))
        return oldest;
    if (!oldest || !oldest[0])
        return floor_buf;
    if (slack_ts_cmp(slack_ts_new(oldest), slack_ts_new(floor_buf)) < 0)
        return floor_buf;
    return oldest;
}

static const char *
slack_event_history_msg_ts_str(struct json_object *msg)
{
    struct json_object *ots;

    if (!msg || !json_object_object_get_ex(msg, "ts", &ots))
        return NULL;
    return json_object_get_string(ots);
}

/*
 * Drop messages older than look.history_catchup_max_days.
 * msgs is oldest-first. Returns new count (prefix may shrink).
 */
static int
slack_event_history_drop_before_floor(struct json_object **msgs, int count)
{
    char floor[64];
    SlackTS floor_ts;
    int i, keep;

    if (!msgs || count <= 0)
        return count;
    if (!slack_event_history_oldest_floor(floor, sizeof(floor)))
        return count;
    floor_ts = slack_ts_new(floor);

    keep = 0;
    for (i = 0; i < count; i++)
    {
        const char *ts = slack_event_history_msg_ts_str(msgs[i]);

        if (ts && ts[0] && slack_ts_cmp(slack_ts_new(ts), floor_ts) < 0)
        {
            if (msgs[i])
                json_object_put(msgs[i]);
            msgs[i] = NULL;
            continue;
        }
        if (keep != i)
        {
            msgs[keep] = msgs[i];
            msgs[i] = NULL;
        }
        keep++;
    }
    return keep;
}

/*
 * Cache tip vs. what the buffer actually holds.
 *
 * Live messages are written through to LMDB the moment they arrive, so the
 * newest cached ts can be a message this session already printed live (and
 * possibly never fetched the backlog before it). Anchoring catch-up on that
 * ts skips everything between the last pre-session message and the first
 * live one — the "history playback is missing this morning" gap.
 *
 * Return the newest cached ts that is not already in the in-memory message
 * list (live print or earlier paint). msgs is oldest-first. Returns 0 when
 * every cached message is already displayed (caller falls back to the day
 * floor / newest page).
 */
static int
slack_event_history_unseen_tip(struct t_slack_channel *channel,
                                struct json_object **msgs, int count,
                                char **out_ts)
{
    int i;

    if (!channel || !msgs || count <= 0 || !out_ts)
        return 0;
    for (i = count - 1; i >= 0; i--)
    {
        const char *ts = slack_event_history_msg_ts_str(msgs[i]);

        if (!ts || !ts[0])
            continue;
        if (slack_message_search(channel->messages, slack_ts_new(ts)))
            continue;
        free(*out_ts);
        *out_ts = strdup(ts);
        return *out_ts != NULL;
    }
    return 0;
}

struct t_slack_history_ctx
{
    struct t_slack_channel *channel;
    int is_replies;
    int page;
    int max_pages; /* 1 for background (wee-slack); config for focus/force */
    int allow_downloads; /* 1 = auto-download/icat files while flushing */
    int dig_older; /* 1 = paging before cache tip; final flush repaints sorted */
    int seeded_from_cache; /* 1 = buffer already painted from LMDB */
    /*
     * 1 = only fetch messages newer than oldest= (no cache re-seed/repaint).
     * Used after history_state=3 so reconnect/focus fill offline gaps.
     */
    int catchup_only;
    int truncated;
    /*
     * oldest= boundary of a catch-up request. Pagination must keep going
     * until a page reaches it: conversations.history returns newest-first,
     * so one page can leave an older backlog hole that the advancing cache
     * tip would never revisit.
     */
    char gap_oldest[64];
    /* retained message objects (json_object_get) until flush */
    struct json_object **msgs;
    int msg_count;
    int msg_cap;
    char parent_id[64];
    char thread_ts[64];
};

static void
slack_event_history_ctx_free(struct t_slack_history_ctx *ctx)
{
    int i;

    if (!ctx)
        return;
    if (ctx->msgs)
    {
        for (i = 0; i < ctx->msg_count; i++)
        {
            if (ctx->msgs[i])
                json_object_put(ctx->msgs[i]);
        }
        free(ctx->msgs);
    }
    free(ctx);
}

static int
slack_event_history_msg_ts_cmp(const void *a, const void *b)
{
    struct json_object *ja = *(struct json_object * const *)a;
    struct json_object *jb = *(struct json_object * const *)b;
    struct json_object *ta, *tb;
    const char *sa = "", *sb = "";
    SlackTS tsa, tsb;

    if (json_object_object_get_ex(ja, "ts", &ta))
        sa = json_object_get_string(ta);
    if (json_object_object_get_ex(jb, "ts", &tb))
        sb = json_object_get_string(tb);
    tsa = slack_ts_new(sa);
    tsb = slack_ts_new(sb);
    return slack_ts_cmp(tsa, tsb);
}

static int
slack_event_history_append_msg(struct t_slack_history_ctx *ctx,
                               struct json_object *msg)
{
    struct json_object **nm;
    struct json_object *ts_obj;
    const char *ts_str = NULL;
    int i;

    if (!ctx || !msg)
        return 0;

    /* dedupe by ts across pages (cursor/latest can overlap edges) */
    if (json_object_object_get_ex(msg, "ts", &ts_obj))
        ts_str = json_object_get_string(ts_obj);
    if (ts_str && ts_str[0])
    {
        for (i = 0; i < ctx->msg_count; i++)
        {
            struct json_object *ots;
            const char *os = NULL;
            if (ctx->msgs[i] &&
                json_object_object_get_ex(ctx->msgs[i], "ts", &ots))
                os = json_object_get_string(ots);
            if (os && strcmp(os, ts_str) == 0)
                return 1; /* already have it */
        }
    }

    if (ctx->msg_count >= ctx->msg_cap)
    {
        int ncap = ctx->msg_cap ? ctx->msg_cap * 2 : 64;
        nm = realloc(ctx->msgs, (size_t)ncap * sizeof(*nm));
        if (!nm)
            return 0;
        ctx->msgs = nm;
        ctx->msg_cap = ncap;
    }
    ctx->msgs[ctx->msg_count] = json_object_get(msg);
    ctx->msg_count++;
    return 1;
}

static void
slack_event_history_phase2_print(struct t_slack_hist_gate *gate)
{
    struct t_slack_history_ctx *ctx;
    struct t_slack_channel *channel;
    struct t_weeslack_workspace *workspace;
    int i, loaded = 0;
    int prev_auto_dl;

    if (!gate)
        return;
    ctx = gate->ctx;
    workspace = gate->workspace;
    channel = ctx ? ctx->channel
        : (gate->live_channel ? gate->live_channel : gate->paint_channel);

    /*
     * Files are on disk. Print with auto_download so /icat runs immediately
     * after each [file] line (print_immediately under context).
     */
    if (gate->live_msg)
    {
        int prev_force = g_force_print_with_files;
        int prev_imm = g_icat_immediate;

        /*
         * Download-done / multi timer: stack is C, not nested Python. Immediate
         * /icat keeps Kitty under this [file] line before any later RTM line.
         */
        g_force_print_with_files = 1;
        g_icat_immediate = 1;
        slack_event_handle_message(workspace, channel, gate->live_msg, 0);
        g_icat_immediate = prev_imm;
        g_force_print_with_files = prev_force;
        json_object_put(gate->live_msg);
        gate->live_msg = NULL;
        free(gate->paint_footer);
        free(gate->req_latest);
        free(gate->req_oldest);
        free(gate);
        return;
    }

    /* Cache seed / dig-older batch: paint_msgs owned by gate when free_paint. */
    if (gate->paint_msgs && gate->paint_channel)
    {
        struct t_slack_history_ctx *cont = gate->continue_ctx;
        struct t_slack_hist_paint *resume = gate->resume_paint;
        char *req_latest = gate->req_latest;
        char *req_oldest = gate->req_oldest;
        char *footer = gate->paint_footer;
        struct json_object **msgs = gate->paint_msgs;
        int count = gate->paint_count;
        int do_free = gate->free_paint_msgs;
        int do_catchup = gate->catchup_after_paint;
        struct t_slack_channel *pch = gate->paint_channel;
        int prev_imm;

        prev_auto_dl = g_history_auto_download;
        prev_imm = g_icat_immediate;
        g_history_auto_download = 1;
        /* Timer/gate context: inline /icat under each [file] (not deferred). */
        g_icat_immediate = 1;
        for (i = 0; i < count; i++)
        {
            if (msgs[i])
            {
                slack_event_handle_message(workspace, pch, msgs[i], 1);
                loaded++;
            }
        }
        g_icat_immediate = prev_imm;
        g_history_auto_download = prev_auto_dl;

        if (footer && pch->buffer)
        {
            weechat_printf(pch->buffer, "%s%s%s",
                            weechat_prefix("network"), footer,
                            weechat_color("reset"));
        }

        if (do_free && msgs)
        {
            for (i = 0; i < count; i++)
            {
                if (msgs[i])
                    json_object_put(msgs[i]);
            }
            free(msgs);
        }
        free(footer);
        free(gate);

        /* Batched seed/repaint: more messages or footer+API via hist_paint. */
        if (resume)
        {
            if (!weechat_hook_timer(1, 0, 1, &slack_event_hist_paint_cb,
                                     resume, NULL))
            {
                if (resume->channel)
                    resume->channel->history_state = 0;
                slack_event_hist_paint_free(resume);
            }
            free(req_latest);
            free(req_oldest);
            return;
        }

        if (cont)
        {
            if (!slack_event_history_request(workspace, cont, NULL,
                                              req_latest, req_oldest))
            {
                if (cont->seeded_from_cache && cont->channel)
                {
                    cont->channel->history_state = 3;
                    cont->channel->history_retries = 0;
                }
                else if (cont->channel)
                    cont->channel->history_state = 0;
                slack_event_history_ctx_free(cont);
            }
        }
        free(req_latest);
        free(req_oldest);

        /*
         * dig-older repaint finished — pull messages newer than the cache
         * tip (missed while offline). Must run after paint so order stays
         * oldest→newest.
         */
        if (do_catchup && pch)
            slack_event_fetch_history_catchup(workspace, pch, 1);
        return;
    }

    prev_auto_dl = g_history_auto_download;
    g_history_auto_download = 1;
    {
        int prev_imm = g_icat_immediate;

        g_icat_immediate = 1;

        if (ctx && ctx->msg_count > 1)
            qsort(ctx->msgs, (size_t)ctx->msg_count, sizeof(ctx->msgs[0]),
                  slack_event_history_msg_ts_cmp);

        if (ctx)
        {
            for (i = 0; i < ctx->msg_count; i++)
            {
                if (ctx->msgs[i])
                {
                    slack_event_handle_message(workspace, channel,
                                                ctx->msgs[i], 1);
                    loaded++;
                }
            }
        }

        g_icat_immediate = prev_imm;
    }

    g_history_auto_download = prev_auto_dl;

    if (channel && channel->buffer && loaded > 0)
    {
        weechat_printf(channel->buffer,
                        "%s--- loaded %d messages from history "
                        "(%d page%s%s) ---%s",
                        weechat_prefix("network"),
                        loaded,
                        ctx && ctx->page > 0 ? ctx->page : 1,
                        (ctx && ctx->page == 1) ? "" : "s",
                        (ctx && ctx->truncated) ? "; truncated, more on Slack" : "",
                        weechat_color("reset"));
    }

    if (channel)
    {
        channel->history_state = 3;
        channel->history_retries = 0;
    }

    if (ctx)
        slack_event_history_ctx_free(ctx);
    free(gate->paint_footer);
    free(gate->req_latest);
    free(gate->req_oldest);
    free(gate);
}

/* Drop in-memory message list for a channel (after buffer clear / repaint). */
static void
slack_event_channel_free_messages(struct t_slack_channel *channel)
{
    struct t_slack_message *m, *next;

    if (!channel)
        return;
    for (m = channel->messages; m; m = next)
    {
        next = m->next;
        m->next = NULL;
        m->prev = NULL;
        slack_message_free(m);
    }
    channel->messages = NULL;
}

/*
 * dig_older final pass: API wrote older msgs into LMDB; clear buffer and
 * repaint full cache oldest→newest so order is correct and unique by ts.
 * With allow_downloads: batched prep+print+/icat (same as cache seed).
 * catchup_after: after paint, fetch messages newer than the cache tip.
 */
static void
slack_event_history_repaint_from_cache(struct t_weeslack_workspace *workspace,
                                        struct t_slack_channel *channel,
                                        int allow_downloads,
                                        int catchup_after)
{
    struct json_object **cached = NULL;
    char *max_ts = NULL, *min_ts = NULL;
    int n, i, lim, prev_dl;
    struct t_slack_hist_paint *paint;

    if (!workspace || !channel || !channel->id || !channel->buffer)
        return;
    if (!slack_cache_ready(workspace))
        return;

    lim = weechat_config_integer(weeslack_config.history_cache_max);
    if (lim < 50)
        lim = 500;

    weechat_buffer_clear(channel->buffer);
    slack_event_channel_free_messages(channel);

    n = slack_cache_load_channel(workspace, channel->id, lim, &cached,
                                  &max_ts, &min_ts);
    free(max_ts);
    free(min_ts);
    if (n <= 0 || !cached)
    {
        free(cached);
        if (catchup_after)
            slack_event_fetch_history_catchup(workspace, channel, 1);
        return;
    }

    /* Text-only: paint immediately (no download wait). */
    if (!allow_downloads)
    {
        prev_dl = g_history_auto_download;
        g_history_auto_download = 0;
        for (i = 0; i < n; i++)
        {
            if (cached[i])
            {
                slack_event_handle_message(workspace, channel, cached[i], 1);
                json_object_put(cached[i]);
            }
        }
        g_history_auto_download = prev_dl;
        free(cached);
        weechat_printf(channel->buffer,
                        "%s--- history %d messages (sorted, deduped) ---%s",
                        weechat_prefix("network"), n, weechat_color("reset"));
        if (catchup_after)
            slack_event_fetch_history_catchup(workspace, channel, 1);
        return;
    }

    /* Previews: batched hist_paint (prep gate + immediate /icat per batch). */
    paint = calloc(1, sizeof(*paint));
    if (!paint)
    {
        prev_dl = g_history_auto_download;
        g_history_auto_download = 0;
        for (i = 0; i < n; i++)
        {
            if (cached[i])
            {
                slack_event_handle_message(workspace, channel, cached[i], 1);
                json_object_put(cached[i]);
            }
        }
        g_history_auto_download = prev_dl;
        free(cached);
        if (catchup_after)
            slack_event_fetch_history_catchup(workspace, channel, 1);
        return;
    }
    paint->workspace = workspace;
    paint->channel = channel;
    paint->ctx = NULL;
    paint->msgs = cached;
    paint->count = n;
    paint->index = 0;
    paint->allow_downloads = 1;
    paint->catchup_after = catchup_after ? 1 : 0;
    paint->footer_kind = 1; /* "history N messages (sorted, deduped)" */
    paint->finish_history_done = 0;
    if (!weechat_hook_timer(1, 0, 1, &slack_event_hist_paint_cb, paint, NULL))
    {
        slack_event_hist_paint_free(paint);
        if (catchup_after)
            slack_event_fetch_history_catchup(workspace, channel, 1);
    }
}

static void
slack_event_history_flush(struct t_weeslack_workspace *workspace,
                          struct t_slack_history_ctx *ctx)
{
    struct t_slack_channel *channel;
    int i;

    if (!ctx)
        return;
    channel = ctx->channel;

    if (ctx->msg_count > 1)
        qsort(ctx->msgs, (size_t)ctx->msg_count, sizeof(ctx->msgs[0]),
              slack_event_history_msg_ts_cmp);

    if (!ctx->dig_older && !ctx->is_replies && ctx->msgs &&
        ctx->msg_count > 0 &&
        slack_event_history_use_day_cap(channel))
        ctx->msg_count = slack_event_history_drop_before_floor(ctx->msgs,
                                                               ctx->msg_count);

    /*
     * Dig-older after a cache seed: new rows are already in LMDB. Do not
     * append them under newer lines — clear and repaint the full cache.
     */
    if (ctx->dig_older && ctx->seeded_from_cache && channel && channel->buffer)
    {
        int allow_dl = ctx->allow_downloads;

        /* Still write-through any msgs not yet put (safety). */
        for (i = 0; i < ctx->msg_count; i++)
        {
            if (ctx->msgs[i] && channel->id)
                slack_cache_put_message(workspace, channel->id, ctx->msgs[i]);
        }
        /* catchup_after=1: after paint, pull messages newer than cache tip. */
        slack_event_history_repaint_from_cache(workspace, channel, allow_dl, 1);
        if (ctx->truncated && channel->buffer)
        {
            weechat_printf(channel->buffer,
                            "%s--- more history available on Slack ---%s",
                            weechat_prefix("network"),
                            weechat_color("reset"));
        }
        channel->history_state = 3;
        channel->history_retries = 0;
        slack_event_history_ctx_free(ctx);
        return;
    }

    /*
     * Catch-up can return messages that belong *before* lines already on
     * screen: the LMDB seed paints the cached (live) tail first, or live
     * traffic prints while a multi-page backlog fetch is in flight. WeeChat
     * prints in call order, so appending would put older lines after newer
     * ones. Once the gap is in the cache, repaint oldest→newest instead.
     */
    if (!ctx->dig_older && ctx->gap_oldest[0] &&
        ctx->msg_count > 0 && channel && channel->buffer &&
        channel->last_message_ts && channel->last_message_ts[0] &&
        slack_cache_ready(workspace))
    {
        const char *newest = slack_event_history_msg_ts_str(
            ctx->msgs[ctx->msg_count - 1]);
        int any_new = 0;

        for (i = 0; i < ctx->msg_count; i++)
        {
            const char *ts = slack_event_history_msg_ts_str(ctx->msgs[i]);

            if (!ts || !ts[0])
                continue;
            if (!slack_message_search(channel->messages, slack_ts_new(ts)))
            {
                any_new = 1;
                break;
            }
        }

        if (any_new && newest && newest[0] &&
            slack_ts_cmp(slack_ts_new(newest),
                         slack_ts_new(channel->last_message_ts)) < 0)
        {
            /* Write-through any rows the page callback did not put yet. */
            for (i = 0; i < ctx->msg_count; i++)
            {
                if (ctx->msgs[i] && channel->id)
                    slack_cache_put_message(workspace, channel->id,
                                             ctx->msgs[i]);
            }
            slack_event_history_repaint_from_cache(workspace, channel,
                                                    ctx->allow_downloads, 0);
            if (ctx->truncated && channel->buffer)
            {
                weechat_printf(channel->buffer,
                                "%s--- more history available on Slack ---%s",
                                weechat_prefix("network"),
                                weechat_color("reset"));
            }
            channel->history_state = 3;
            channel->history_retries = 0;
            slack_event_history_ctx_free(ctx);
            return;
        }
    }

    /*
     * API pages / catch-up: either text-only (background) or batched
     * prep + immediate /icat (same path as cache seed) so previews stay
     * under each [file] in chronological order.
     */
    if (!channel || !channel->buffer || ctx->msg_count <= 0)
    {
        if (channel)
        {
            channel->history_state = 3;
            channel->history_retries = 0;
        }
        slack_event_history_ctx_free(ctx);
        return;
    }

    if (!ctx->allow_downloads)
    {
        int prev_auto_dl = g_history_auto_download;
        int loaded = 0;

        g_history_auto_download = 0;
        for (i = 0; i < ctx->msg_count; i++)
        {
            if (ctx->msgs[i])
            {
                slack_event_handle_message(workspace, channel, ctx->msgs[i], 1);
                loaded++;
            }
        }
        g_history_auto_download = prev_auto_dl;

        if (loaded > 0)
        {
            weechat_printf(channel->buffer,
                            "%s--- loaded %d messages from history "
                            "(%d page%s%s) ---%s",
                            weechat_prefix("network"),
                            loaded,
                            ctx->page > 0 ? ctx->page : 1,
                            (ctx->page == 1) ? "" : "s",
                            ctx->truncated ? "; truncated, more on Slack" : "",
                            weechat_color("reset"));
        }
        channel->history_state = 3;
        channel->history_retries = 0;
        slack_event_history_ctx_free(ctx);
        return;
    }

    {
        struct t_slack_hist_paint *paint;
        int nmsgs = ctx->msg_count;

        paint = calloc(1, sizeof(*paint));
        if (!paint)
        {
            /* Alloc failed: text-only fallback so history still lands. */
            int prev_auto_dl = g_history_auto_download;
            int loaded = 0;

            g_history_auto_download = 0;
            for (i = 0; i < ctx->msg_count; i++)
            {
                if (ctx->msgs[i])
                {
                    slack_event_handle_message(workspace, channel,
                                                ctx->msgs[i], 1);
                    loaded++;
                }
            }
            g_history_auto_download = prev_auto_dl;
            if (loaded > 0)
            {
                weechat_printf(channel->buffer,
                                "%s--- loaded %d messages from history "
                                "(%d page%s%s) ---%s",
                                weechat_prefix("network"),
                                loaded,
                                ctx->page > 0 ? ctx->page : 1,
                                (ctx->page == 1) ? "" : "s",
                                ctx->truncated ? "; truncated, more on Slack" : "",
                                weechat_color("reset"));
            }
            channel->history_state = 3;
            channel->history_retries = 0;
            slack_event_history_ctx_free(ctx);
            return;
        }

        paint->workspace = workspace;
        paint->channel = channel;
        paint->ctx = NULL;
        paint->msgs = ctx->msgs;
        paint->count = nmsgs;
        paint->index = 0;
        paint->allow_downloads = 1;
        paint->footer_kind = 2;
        paint->api_page = ctx->page > 0 ? ctx->page : 1;
        paint->api_truncated = ctx->truncated ? 1 : 0;
        paint->finish_history_done = 1;
        /* Steal message array; free the rest of ctx. */
        ctx->msgs = NULL;
        ctx->msg_count = 0;
        ctx->msg_cap = 0;
        slack_event_history_ctx_free(ctx);

        /* history_state stays 2 until paint finish. */
        if (!weechat_hook_timer(1, 0, 1, &slack_event_hist_paint_cb,
                                 paint, NULL))
        {
            channel->history_state = 0;
            slack_event_hist_paint_free(paint);
        }
    }
}

static void slack_event_history_cb(struct t_weeslack_workspace *workspace,
                                    int return_code, const char *output,
                                    void *user_data);

static int
slack_event_history_request(struct t_weeslack_workspace *workspace,
                            struct t_slack_history_ctx *ctx,
                            const char *cursor,
                            const char *latest,
                            const char *oldest)
{
    struct json_object *params;
    const char *method;
    char latest_n[64];
    char oldest_n[64];

    if (!workspace || !ctx || !ctx->channel)
        return 0;

    params = json_object_new_object();
    if (!params)
        return 0;

    latest_n[0] = '\0';
    oldest_n[0] = '\0';
    if (latest && latest[0] &&
        !slack_ts_normalize(latest, latest_n, sizeof(latest_n)))
        latest = NULL; /* drop unusable bound rather than 400 the request */
    else if (latest_n[0])
        latest = latest_n;
    if (oldest && oldest[0] &&
        !slack_ts_normalize(oldest, oldest_n, sizeof(oldest_n)))
        oldest = NULL;
    else if (oldest_n[0])
        oldest = oldest_n;

    /*
     * Remember the catch-up boundary so the response callback can keep
     * paging until this ts is reached (see gap_oldest). Only the first
     * request carries oldest=; later pages use a cursor.
     */
    if (oldest && oldest[0] && !ctx->gap_oldest[0])
        snprintf(ctx->gap_oldest, sizeof(ctx->gap_oldest), "%s", oldest);

    if (ctx->is_replies)
    {
        method = "conversations.replies";
        json_object_object_add(params, "channel",
                               json_object_new_string(ctx->parent_id));
        json_object_object_add(params, "ts",
                               json_object_new_string(ctx->thread_ts));
    }
    else
    {
        method = "conversations.history";
        json_object_object_add(params, "channel",
                               json_object_new_string(ctx->channel->id));
    }
    {
        int page = weechat_config_integer(weeslack_config.history_fetch_count);
        if (page < 1)
            page = SLACK_HISTORY_PAGE_SIZE;
        if (page > 1000)
            page = 1000;
        json_object_object_add(params, "limit",
                               json_object_new_int(page));
    }
    if (cursor && cursor[0])
        json_object_object_add(params, "cursor",
                               json_object_new_string(cursor));
    else if (latest && latest[0])
    {
        /* older API shape: page older than this ts (exclusive) */
        json_object_object_add(params, "latest",
                               json_object_new_string(latest));
        json_object_object_add(params, "inclusive",
                               json_object_new_boolean(0));
    }
    else if (oldest && oldest[0])
    {
        /* catch-up: only messages after cached max ts */
        json_object_object_add(params, "oldest",
                               json_object_new_string(oldest));
        json_object_object_add(params, "inclusive",
                               json_object_new_boolean(0));
    }

    if (!slack_http_request_new_flags(workspace, method, params,
                                      SLACK_HTTP_SLOW,
                                      slack_event_history_cb, ctx))
    {
        json_object_put(params);
        return 0;
    }
    json_object_put(params);
    return 1;
}

static void
slack_event_history_cb(struct t_weeslack_workspace *workspace,
                        int return_code, const char *output,
                        void *user_data)
{
    struct t_slack_history_ctx *ctx = user_data;
    struct t_slack_channel *channel;
    const char *api_name;
    struct json_object *json, *messages_obj = NULL;
    const char *next_cursor = NULL;
    int has_more = 0;

    if (!ctx)
        return;

    channel = ctx->channel;
    api_name = ctx->is_replies ? "conversations.replies" : "conversations.history";

    if (return_code != 0 || !output)
    {
        if (ctx->msg_count > 0)
            slack_event_history_flush(workspace, ctx);
        else
        {
            /*
             * Mark done so background pacing does not spin forever on the
             * same channel after hard failures / exhausted retries.
             */
            if (channel)
                channel->history_state = 3;
            slack_event_history_ctx_free(ctx);
        }
        return;
    }

    json = slack_json_decode(output);
    if (!json)
    {
        if (ctx->msg_count > 0)
            slack_event_history_flush(workspace, ctx);
        else
        {
            if (channel)
                channel->history_state = 3;
            slack_event_history_ctx_free(ctx);
        }
        return;
    }

    if (slack_api_check_error(workspace, json, api_name))
    {
        struct json_object *err_obj = NULL;
        const char *err = NULL;

        if (json_object_object_get_ex(json, "error", &err_obj))
            err = json_object_get_string(err_obj);

        /*
         * Catch-up with a bad oldest (pre-normalize legacy tip, or stale
         * cache key) must not leave history_state stuck at 3 with an empty
         * buffer. Retry once as a plain recent-page fetch.
         */
        if (ctx->catchup_only && ctx->msg_count == 0 && err &&
            (strcmp(err, "invalid_ts_oldest") == 0 ||
             strcmp(err, "invalid_ts_latest") == 0))
        {
            ctx->catchup_only = 0;
            /* Retry is an unbounded newest page: no gap boundary to chase. */
            ctx->gap_oldest[0] = '\0';
            json_object_put(json);
            if (slack_event_history_request(workspace, ctx, NULL, NULL, NULL))
                return;
            if (channel)
                channel->history_state = 0;
            slack_event_history_ctx_free(ctx);
            return;
        }

        if (ctx->msg_count > 0)
            slack_event_history_flush(workspace, ctx);
        else
        {
            if (channel)
                channel->history_state = 3;
            slack_event_history_ctx_free(ctx);
        }
        json_object_put(json);
        return;
    }

    if (json_object_object_get_ex(json, "messages", &messages_obj))
    {
        int count = json_object_array_length(messages_obj);
        int start = ctx->is_replies ? 1 : 0;
        int i;

        for (i = start; i < count; i++)
        {
            struct json_object *msg_obj =
                json_object_array_get_idx(messages_obj, i);
            slack_event_history_append_msg(ctx, msg_obj);
            /* LMDB write-through (channel history seed). */
            if (!ctx->is_replies && ctx->channel && ctx->channel->id)
                slack_cache_put_message(workspace, ctx->channel->id, msg_obj);
        }
    }

    {
        struct json_object *hm;
        if (json_object_object_get_ex(json, "has_more", &hm))
            has_more = json_object_get_boolean(hm);
    }
    {
        struct json_object *meta, *cobj;
        if (json_object_object_get_ex(json, "response_metadata", &meta) &&
            json_object_object_get_ex(meta, "next_cursor", &cobj))
        {
            next_cursor = json_object_get_string(cobj);
            if (next_cursor && !next_cursor[0])
                next_cursor = NULL;
        }
    }

    ctx->page++;

    {
        char latest_buf[64];
        char floor_buf[64];
        const char *page_cursor = next_cursor;
        const char *page_latest = NULL;
        int past_floor = 0;

        if (ctx->catchup_only && messages_obj &&
            slack_event_history_use_day_cap(ctx->channel) &&
            slack_event_history_oldest_floor(floor_buf, sizeof(floor_buf)))
        {
            int mcount = json_object_array_length(messages_obj);

            if (mcount > 0)
            {
                struct json_object *om =
                    json_object_array_get_idx(messages_obj, mcount - 1);
                struct json_object *ots;

                if (om && json_object_object_get_ex(om, "ts", &ots))
                {
                    const char *os = json_object_get_string(ots);

                    if (os && os[0] &&
                        slack_ts_cmp(slack_ts_new(os),
                                     slack_ts_new(floor_buf)) < 0)
                        past_floor = 1;
                }
            }
        }
        if (past_floor)
        {
            json_object_put(json);
            slack_event_history_flush(workspace, ctx);
            return;
        }

        /*
         * Catch-up paging: conversations.history is newest-first, so keep
         * walking older pages until the page reaches the oldest= boundary.
         * Stopping after one page leaves the older half of the backlog in a
         * hole that the advancing cache tip can never revisit.
         */
        if (ctx->gap_oldest[0] && !ctx->is_replies && messages_obj)
        {
            int mcount = json_object_array_length(messages_obj);

            if (mcount > 0)
            {
                const char *page_oldest = slack_event_history_msg_ts_str(
                    json_object_array_get_idx(messages_obj, mcount - 1));

                if (page_oldest && page_oldest[0] &&
                    slack_ts_cmp(slack_ts_new(page_oldest),
                                 slack_ts_new(ctx->gap_oldest)) <= 0)
                {
                    json_object_put(json);
                    slack_event_history_flush(workspace, ctx);
                    return;
                }
            }
        }

        latest_buf[0] = '\0';
        /* Prefer cursor; fall back to oldest message ts as latest= for older
         * responses that only set has_more. */
        if (!page_cursor && has_more && messages_obj)
        {
            int mcount = json_object_array_length(messages_obj);
            if (mcount > 0)
            {
                struct json_object *oldest =
                    json_object_array_get_idx(messages_obj, mcount - 1);
                struct json_object *ots;
                if (oldest &&
                    json_object_object_get_ex(oldest, "ts", &ots))
                {
                    const char *ots_s = json_object_get_string(ots);
                    if (ots_s && ots_s[0])
                    {
                        snprintf(latest_buf, sizeof(latest_buf), "%s", ots_s);
                        page_latest = latest_buf;
                    }
                }
            }
        }

        {
            int max_pages = ctx->max_pages > 0 ? ctx->max_pages
                                              : slack_event_history_max_pages();

            /*
             * A catch-up with oldest= must actually reach that boundary.
             * Allow it to page up to the soft cap; the slow queue paces the
             * requests, and gap_oldest stops it as soon as we get there.
             * Channels are day-capped, so this is bounded; DMs keep the
             * configured page count (their anchor can be months old).
             * Background history (allow_downloads=0) stays one page.
             */
            if (ctx->gap_oldest[0] && ctx->allow_downloads &&
                slack_event_history_use_day_cap(ctx->channel) &&
                max_pages < SLACK_HISTORY_MAX_PAGES_SOFT)
                max_pages = SLACK_HISTORY_MAX_PAGES_SOFT;

            if ((page_cursor || page_latest) && ctx->page < max_pages)
            {
                char *cursor_copy = page_cursor ? strdup(page_cursor) : NULL;
                char *latest_copy = page_latest ? strdup(page_latest) : NULL;

                json_object_put(json);
                if (slack_event_history_request(workspace, ctx,
                                                cursor_copy, latest_copy,
                                                NULL))
                {
                    free(cursor_copy);
                    free(latest_copy);
                    return;
                }
                free(cursor_copy);
                free(latest_copy);
                ctx->truncated = 1;
                slack_event_history_flush(workspace, ctx);
                return;
            }

            if ((has_more || next_cursor) && ctx->page >= max_pages)
                ctx->truncated = 1;
            else if (has_more || next_cursor)
                ctx->truncated = 1;
        }
    }

    json_object_put(json);
    slack_event_history_flush(workspace, ctx);
}

/*
 * max_pages:
 *   0  → use look.history_max_pages
 *   >0 → hard cap for this fetch (background uses 1, like wee-slack)
 * allow_downloads:
 *   1 → auto-download + /icat while printing history (focus / loadhistory)
 *   0 → text only (background history)
 */
/*
 * max_pages: 0 → look.history_max_pages; dig_older: /loadhistory past cache tip.
 * allow_downloads: 1 → auto-download + /icat while printing.
 */
static void
slack_event_history_ensure_buffer(struct t_slack_channel *channel)
{
    struct t_slack_buffer *sbuf;

    if (!channel || !channel->id)
        return;
    if (channel->buffer)
        return;
    sbuf = slack_buffer_search_by_channel(channel->id);
    if (sbuf && sbuf->buffer)
    {
        channel->buffer = sbuf->buffer;
        if (!sbuf->channel)
            sbuf->channel = channel;
    }
}

/*
 * Batched cache paint: at most SLACK_HIST_PAINT_BATCH messages per timer tick
 * so WeeChat (buflist/logger/trigger) can breathe. With allow_downloads each
 * batch prefetches files then prints with immediate /icat under each [file].
 */
enum { SLACK_HIST_PAINT_BATCH = 20 };

static void
slack_event_hist_paint_free(struct t_slack_hist_paint *p)
{
    int i;

    if (!p)
        return;
    if (p->msgs)
    {
        for (i = p->index; i < p->count; i++)
        {
            if (p->msgs[i])
                json_object_put(p->msgs[i]);
        }
        free(p->msgs);
    }
    free(p->req_latest);
    free(p->req_oldest);
    if (p->ctx)
        slack_event_history_ctx_free(p->ctx);
    free(p);
}

/* Finish hist_paint: footer, optional API / catch-up, free job. */
static void
slack_event_hist_paint_finish(struct t_slack_hist_paint *p)
{
    struct t_weeslack_workspace *ws;
    struct t_slack_history_ctx *ctx;
    struct t_slack_channel *ch;
    char *req_latest, *req_oldest;
    int catchup_after, footer_kind, count;
    int api_page, api_truncated, finish_done;

    if (!p)
        return;

    ws = p->workspace;
    ch = p->channel;
    ctx = p->ctx;
    p->ctx = NULL;
    req_latest = p->req_latest;
    p->req_latest = NULL;
    req_oldest = p->req_oldest;
    p->req_oldest = NULL;
    catchup_after = p->catchup_after;
    footer_kind = p->footer_kind;
    count = p->count;
    api_page = p->api_page;
    api_truncated = p->api_truncated;
    finish_done = p->finish_history_done;
    free(p->msgs);
    p->msgs = NULL;
    free(p);

    if (ch && ch->buffer && count > 0)
    {
        if (footer_kind == 1)
            weechat_printf(ch->buffer,
                            "%s--- history %d messages (sorted, deduped) ---%s",
                            weechat_prefix("network"), count,
                            weechat_color("reset"));
        else if (footer_kind == 2)
            weechat_printf(ch->buffer,
                            "%s--- loaded %d messages from history "
                            "(%d page%s%s) ---%s",
                            weechat_prefix("network"),
                            count,
                            api_page > 0 ? api_page : 1,
                            (api_page == 1) ? "" : "s",
                            api_truncated ? "; truncated, more on Slack" : "",
                            weechat_color("reset"));
        else
            weechat_printf(ch->buffer,
                            "%s--- loaded %d messages from cache ---%s",
                            weechat_prefix("network"), count,
                            weechat_color("reset"));
    }

    if (finish_done && ch)
    {
        ch->history_state = 3;
        ch->history_retries = 0;
    }

    if (ctx)
    {
        /*
         * Keep allow_downloads so API catch-up / dig pages after seed also
         * use batched prep + immediate /icat (placement stays chronological).
         */
        if (!slack_event_history_request(ws, ctx, NULL, req_latest, req_oldest))
        {
            if (ctx->channel)
            {
                ctx->channel->history_state = 3;
                ctx->channel->history_retries = 0;
            }
            slack_event_history_ctx_free(ctx);
        }
        free(req_latest);
        free(req_oldest);
        return;
    }

    free(req_latest);
    free(req_oldest);
    if (catchup_after && ws && ch)
        slack_event_fetch_history_catchup(ws, ch, 1);
}

static int
slack_event_hist_paint_cb(const void *pointer, void *data, int remaining_calls)
{
    struct t_slack_hist_paint *p = (void *)pointer;
    int n, prev_dl, prev_imm, batch_end, bi;
    struct t_slack_hist_gate *gate;
    struct json_object **batch_msgs;

    (void)data;
    (void)remaining_calls;

    if (!p)
        return WEECHAT_RC_ERROR;

    if (weeslack_plugin_unloading || !p->workspace || !p->channel ||
        !p->channel->buffer)
    {
        if (p->channel && p->channel->history_state == 2)
            p->channel->history_state = 0;
        slack_event_hist_paint_free(p);
        return WEECHAT_RC_OK;
    }

    if (p->index >= p->count)
    {
        slack_event_hist_paint_finish(p);
        return WEECHAT_RC_OK;
    }

    /* Text-only: print a batch and reschedule (no download / icat). */
    if (!p->allow_downloads)
    {
        prev_dl = g_history_auto_download;
        g_history_auto_download = 0;
        n = 0;
        while (p->index < p->count && n < SLACK_HIST_PAINT_BATCH)
        {
            if (p->msgs[p->index])
            {
                slack_event_handle_message(p->workspace, p->channel,
                                            p->msgs[p->index], 1);
                json_object_put(p->msgs[p->index]);
                p->msgs[p->index] = NULL;
            }
            p->index++;
            n++;
        }
        g_history_auto_download = prev_dl;

        if (p->index < p->count)
        {
            if (!weechat_hook_timer(1, 0, 1, &slack_event_hist_paint_cb,
                                     p, NULL))
            {
                if (p->channel)
                    p->channel->history_state = 0;
                slack_event_hist_paint_free(p);
            }
        }
        else
            slack_event_hist_paint_finish(p);
        return WEECHAT_RC_OK;
    }

    /*
     * Previews: prep files for this batch, then phase2 prints with immediate
     * /icat. resume_paint continues the job after the gate completes.
     */
    batch_end = p->index + SLACK_HIST_PAINT_BATCH;
    if (batch_end > p->count)
        batch_end = p->count;
    n = batch_end - p->index;
    if (n <= 0)
    {
        slack_event_hist_paint_finish(p);
        return WEECHAT_RC_OK;
    }

    batch_msgs = calloc((size_t)n, sizeof(*batch_msgs));
    gate = calloc(1, sizeof(*gate));
    if (!batch_msgs || !gate)
    {
        free(batch_msgs);
        free(gate);
        /* Fall back: text-only for this batch (keep advancing). */
        prev_dl = g_history_auto_download;
        prev_imm = g_icat_immediate;
        g_history_auto_download = 0;
        g_icat_immediate = 0;
        while (p->index < batch_end)
        {
            if (p->msgs[p->index])
            {
                slack_event_handle_message(p->workspace, p->channel,
                                            p->msgs[p->index], 1);
                json_object_put(p->msgs[p->index]);
                p->msgs[p->index] = NULL;
            }
            p->index++;
        }
        g_history_auto_download = prev_dl;
        g_icat_immediate = prev_imm;
        if (p->index < p->count)
        {
            if (!weechat_hook_timer(1, 0, 1, &slack_event_hist_paint_cb,
                                     p, NULL))
            {
                if (p->channel)
                    p->channel->history_state = 0;
                slack_event_hist_paint_free(p);
            }
        }
        else
            slack_event_hist_paint_finish(p);
        return WEECHAT_RC_OK;
    }

    bi = 0;
    while (p->index < batch_end)
    {
        if (p->msgs[p->index])
        {
            batch_msgs[bi++] = p->msgs[p->index];
            p->msgs[p->index] = NULL;
        }
        p->index++;
    }

    gate->workspace = p->workspace;
    gate->paint_channel = p->channel;
    gate->paint_msgs = batch_msgs;
    gate->paint_count = bi;
    gate->free_paint_msgs = 1;
    gate->resume_paint = p;
    gate->remaining = 1;
    for (n = 0; n < bi; n++)
    {
        if (batch_msgs[n])
            slack_event_history_prep_message_files(
                p->workspace, p->channel, batch_msgs[n],
                p->channel->buffer, gate);
    }
    /* Releases hold; phase2 prints (immediate icat) then resumes paint. */
    slack_event_hist_gate_done_one(gate);
    return WEECHAT_RC_OK;
}

static void
slack_event_history_start(struct t_weeslack_workspace *workspace,
                           struct t_slack_channel *channel,
                           int is_replies,
                           int max_pages,
                           int allow_downloads,
                           int dig_older)
{
    struct t_slack_history_ctx *ctx;
    struct json_object **cached = NULL;
    char *max_ts = NULL;
    char *min_ts = NULL;
    int cached_n = 0;
    int i;
    const char *req_latest = NULL;
    const char *req_oldest = NULL;
    char oldest_floor[64];

    if (!workspace || !channel || !channel->id)
        return;

    if (channel->history_state == 2 || channel->history_state == 3)
        return;

    /* Reloads / re-list can leave channel->buffer NULL while the WeeChat
     * buffer still exists — re-link so cache seed can paint. */
    slack_event_history_ensure_buffer(channel);

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return;
    ctx->channel = channel;
    ctx->is_replies = is_replies;
    ctx->page = 0;
    ctx->max_pages = max_pages > 0 ? max_pages
                                    : slack_event_history_max_pages();
    ctx->allow_downloads = allow_downloads ? 1 : 0;
    ctx->dig_older = dig_older ? 1 : 0;
    ctx->seeded_from_cache = 0;
    channel->history_state = 2;

    if (is_replies)
    {
        if (strncmp(channel->id, "thread_", 7) == 0)
        {
            const char *rest = channel->id + 7;
            const char *us = strchr(rest, '_');
            if (us)
            {
                size_t n = (size_t)(us - rest);
                if (n < sizeof(ctx->parent_id))
                {
                    memcpy(ctx->parent_id, rest, n);
                    ctx->parent_id[n] = '\0';
                    snprintf(ctx->thread_ts, sizeof(ctx->thread_ts), "%s",
                             us + 1);
                }
            }
        }

        if (!ctx->parent_id[0] || !ctx->thread_ts[0])
        {
            channel->history_state = 0;
            slack_event_history_ctx_free(ctx);
            return;
        }
    }

    /*
     * LMDB seed: paint a recent window (never dump the whole cache on
     * focus — that looks like “loading all history” and recent lines land
     * last). /loadhistory (dig_older) may load history_cache_max.
     * Then conversations.history for catch-up (newer than tip) or dig-older.
     */
    if (!is_replies && channel->buffer && slack_cache_ready(workspace))
    {
        int lim;

        if (dig_older)
        {
            lim = weechat_config_integer(weeslack_config.history_cache_max);
            if (lim < 50)
                lim = weechat_config_integer(
                    weeslack_config.history_fetch_count);
        }
        else
        {
            /* Focus: newest history_fetch_count only (cache walk is newest-first). */
            lim = weechat_config_integer(weeslack_config.history_fetch_count);
        }
        if (lim < 1)
            lim = SLACK_HISTORY_PAGE_SIZE;

        cached_n = slack_cache_load_channel(workspace, channel->id, lim,
                                            &cached, &max_ts, &min_ts);
        /* Focus/open on channels: do not replay cache older than the
         * catch-up window. DMs keep the last N messages (sparse). */
        if (!dig_older && slack_event_history_use_day_cap(channel) &&
            cached_n > 0 && cached)
        {
            cached_n = slack_event_history_drop_before_floor(cached, cached_n);
            if (cached_n <= 0)
            {
                free(cached);
                cached = NULL;
                cached_n = 0;
                free(min_ts);
                min_ts = NULL;
                /* Keep max_ts only if it is still inside the window; else
                 * API catch-up uses the day floor. */
                if (max_ts && max_ts[0] &&
                    slack_event_history_oldest_floor(oldest_floor,
                                                      sizeof(oldest_floor)) &&
                    slack_ts_cmp(slack_ts_new(max_ts),
                                 slack_ts_new(oldest_floor)) < 0)
                {
                    free(max_ts);
                    max_ts = NULL;
                }
            }
            else
            {
                const char *mts = slack_event_history_msg_ts_str(cached[0]);

                free(min_ts);
                min_ts = (mts && mts[0]) ? strdup(mts) : NULL;
            }
        }
        /*
         * Live messages are written to LMDB immediately, so the newest
         * cached ts may be a message this session already printed live
         * (possibly the first one after an offline gap). Catch-up must be
         * anchored on the newest cached message the buffer has not shown
         * yet, otherwise everything before that live message is skipped and
         * the gap is never fetched again.
         */
        if (!dig_older && cached_n > 0 && cached &&
            !slack_event_history_unseen_tip(channel, cached, cached_n,
                                             &max_ts))
        {
            /* Whole window already displayed: use a fresh newest page. */
            free(max_ts);
            max_ts = NULL;
        }
        if (cached_n > 0 && cached)
        {
            struct t_slack_hist_paint *paint;

            /* Drop leftover lines from a prior unbounded seed this session. */
            if (!dig_older && channel->buffer)
            {
                weechat_buffer_clear(channel->buffer);
                slack_event_channel_free_messages(channel);
            }

            ctx->seeded_from_cache = 1;

            if (dig_older && min_ts && min_ts[0])
            {
                req_latest = min_ts;
                ctx->dig_older = 1;
            }
            else if (max_ts && max_ts[0])
            {
                /* One page of messages newer than the cache tip.
                 * Channels: also not older than history_catchup_max_days. */
                req_oldest = slack_event_history_use_day_cap(channel)
                    ? slack_event_history_clamp_oldest(
                        max_ts, oldest_floor, sizeof(oldest_floor))
                    : max_ts;
                ctx->max_pages = slack_event_history_max_pages();
                if (ctx->max_pages < 1)
                    ctx->max_pages = 1;
                if (ctx->max_pages > SLACK_HISTORY_MAX_PAGES_SOFT)
                    ctx->max_pages = SLACK_HISTORY_MAX_PAGES_SOFT;
                ctx->dig_older = 0;
            }

            paint = calloc(1, sizeof(*paint));
            if (!paint)
            {
                /* Alloc failed: free cache msgs and fall through to API only */
                for (i = 0; i < cached_n; i++)
                {
                    if (cached[i])
                        json_object_put(cached[i]);
                }
                free(cached);
                cached = NULL;
                cached_n = 0;
            }
            else
            {
                paint->workspace = workspace;
                paint->channel = channel;
                paint->ctx = ctx;
                paint->msgs = cached;
                paint->count = cached_n;
                paint->index = 0;
                paint->allow_downloads = allow_downloads ? 1 : 0;
                paint->req_latest = (req_latest && req_latest[0])
                    ? strdup(req_latest) : NULL;
                paint->req_oldest = (req_oldest && req_oldest[0])
                    ? strdup(req_oldest) : NULL;
                paint->catchup_after = 0;
                paint->footer_kind = 0;
                paint->api_page = 0;
                paint->api_truncated = 0;
                paint->finish_history_done = 0;
                cached = NULL;
                free(max_ts);
                free(min_ts);
                max_ts = min_ts = NULL;
                /*
                 * Do not free ctx — paint job owns it until API starts.
                 * history_state stays 2 while painting.
                 */
                if (!weechat_hook_timer(1, 0, 1, &slack_event_hist_paint_cb,
                                         paint, NULL))
                {
                    slack_event_hist_paint_free(paint);
                    channel->history_state = 0;
                }
                return;
            }
        }
        else if (cached)
        {
            free(cached);
            cached = NULL;
        }
    }

    /* First API load on channels: last N days only. DMs: unbounded recent
     * page so a quiet private chat is not empty. */
    if (!dig_older && !req_latest &&
        slack_event_history_use_day_cap(channel))
        req_oldest = slack_event_history_clamp_oldest(
            req_oldest, oldest_floor, sizeof(oldest_floor));

    if (!slack_event_history_request(workspace, ctx, NULL, req_latest,
                                      req_oldest))
    {
        free(max_ts);
        free(min_ts);
        if (cached_n > 0)
        {
            channel->history_state = 3;
            channel->history_retries = 0;
            slack_event_history_ctx_free(ctx);
            return;
        }
        channel->history_state = 0;
        slack_event_history_ctx_free(ctx);
        return;
    }

    free(max_ts);
    free(min_ts);
}

/*
 * Never paint hundreds of history lines inside buffer_switch / signal
 * handlers: that reenters buflist+trigger and SEGV'd (strdup garbage).
 * Defer the real work to the next main-loop tick.
 */
struct t_slack_hist_defer
{
    struct t_weeslack_workspace *workspace;
    struct t_slack_channel *channel;
    int is_replies;
    int max_pages;
    int allow_downloads;
    int dig_older;
};

static int
slack_event_history_defer_cb(const void *pointer, void *data,
                              int remaining_calls)
{
    struct t_slack_hist_defer *d = (void *)pointer;

    (void)data;
    (void)remaining_calls;

    if (!d)
        return WEECHAT_RC_ERROR;

    if (!weeslack_plugin_unloading && d->workspace && d->channel &&
        d->channel->id &&
        (d->channel->history_state == 0 || d->channel->history_state == 1))
    {
        /* state 1 = deferred queue; start clears to 2 */
        d->channel->history_state = 0;
        slack_event_history_start(d->workspace, d->channel, d->is_replies,
                                   d->max_pages, d->allow_downloads,
                                   d->dig_older);
    }
    free(d);
    return WEECHAT_RC_OK;
}

static void
slack_event_history_start_deferred(struct t_weeslack_workspace *workspace,
                                    struct t_slack_channel *channel,
                                    int is_replies,
                                    int max_pages,
                                    int allow_downloads,
                                    int dig_older)
{
    struct t_slack_hist_defer *d;

    if (!workspace || !channel)
        return;
    if (channel->history_state == 2 || channel->history_state == 3)
        return;
    if (channel->history_state == 1)
        return; /* already scheduled */

    d = calloc(1, sizeof(*d));
    if (!d)
    {
        /* Fall back to sync only if alloc fails */
        slack_event_history_start(workspace, channel, is_replies, max_pages,
                                   allow_downloads, dig_older);
        return;
    }
    d->workspace = workspace;
    d->channel = channel;
    d->is_replies = is_replies ? 1 : 0;
    d->max_pages = max_pages;
    d->allow_downloads = allow_downloads ? 1 : 0;
    d->dig_older = dig_older ? 1 : 0;
    channel->history_state = 1; /* queued */

    if (!weechat_hook_timer(1, 0, 1, &slack_event_history_defer_cb, d, NULL))
    {
        channel->history_state = 0;
        free(d);
        slack_event_history_start(workspace, channel, is_replies, max_pages,
                                   allow_downloads, dig_older);
    }
}

void
slack_event_fetch_history(struct t_weeslack_workspace *workspace,
                           struct t_slack_channel *channel)
{
    if (!workspace || !channel)
        return;

    if (channel->history_state == 3)
        return;
    if (channel->history_state == 2 || channel->history_state == 1)
        return;

    /*
     * Focus / lazy load: cache seed with file prep + inline /icat (batched),
     * then text-only API catch-up. Defer off buffer_switch so buflist/trigger
     * are not reentered mid-signal. Background/catch-up stay text-only.
     */
    if (channel->type == SLACK_CHANNEL_TYPE_THREAD)
        slack_event_history_start_deferred(workspace, channel, 1, 0, 1, 0);
    else
        slack_event_history_start_deferred(workspace, channel, 0, 0, 1, 0);
}

/*
 * Fetch only messages newer than the cache tip / last painted ts.
 * Fills gaps after reconnect or long unfocused periods without re-seeding
 * the whole buffer (full Slack client does this on channel open).
 *
 * force=1: ignore focus throttle (RTM hello, after dig-older).
 */
void
slack_event_fetch_history_catchup(struct t_weeslack_workspace *workspace,
                                   struct t_slack_channel *channel,
                                   int force)
{
    enum { CATCHUP_THROTTLE_SEC = 20, CATCHUP_MIN_PAGES = 1 };
    struct t_slack_history_ctx *ctx;
    struct json_object **tip_msgs = NULL;
    char *max_ts = NULL;
    char *min_ts = NULL;
    const char *oldest = NULL;
    char oldest_hold[64];
    int pages;

    if (!workspace || !channel || !channel->id)
        return;
    if (!workspace->connected && !force)
        return;
    if (channel->history_state == 2)
        return;
    /* First load still goes through full fetch_history. */
    if (!force && channel->history_state != 3)
        return;
    if (channel->type == SLACK_CHANNEL_TYPE_THREAD)
        return;

    if (!force && channel->last_history_catchup > 0)
    {
        time_t now = time(NULL);
        if (now >= channel->last_history_catchup &&
            (now - channel->last_history_catchup) < CATCHUP_THROTTLE_SEC)
            return;
    }

    if (slack_cache_ready(workspace))
    {
        /* limit=1: walk from newest — max_ts is the channel tip. */
        if (slack_cache_load_channel(workspace, channel->id, 1, &tip_msgs,
                                      &max_ts, &min_ts) > 0 &&
            tip_msgs && tip_msgs[0])
            json_object_put(tip_msgs[0]);
        free(tip_msgs);
        free(min_ts);
        min_ts = NULL;
    }

    if (max_ts && max_ts[0])
        oldest = max_ts;
    else if (channel->last_message_ts && channel->last_message_ts[0])
        oldest = channel->last_message_ts;

    if (slack_event_history_use_day_cap(channel))
    {
        char floor_buf[64];

        oldest = slack_event_history_clamp_oldest(oldest, floor_buf,
                                                   sizeof(floor_buf));
        if (oldest == floor_buf)
        {
            snprintf(oldest_hold, sizeof(oldest_hold), "%s", floor_buf);
            oldest = oldest_hold;
        }
    }

    if (!oldest || !oldest[0])
    {
        free(max_ts);
        /* No tip and no day-cap — fall back to a normal first load. */
        if (channel->history_state == 3)
            channel->history_state = 0;
        slack_event_fetch_history(workspace, channel);
        return;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
    {
        free(max_ts);
        return;
    }
    ctx->channel = channel;
    ctx->is_replies = 0;
    ctx->page = 0;
    ctx->catchup_only = 1;
    ctx->seeded_from_cache = 1;
    ctx->dig_older = 0;
    /* Batched prep + immediate /icat so catch-up keeps placement in order.
     * Catch-up is only messages newer than the tip — never a 10-page
     * /loadhistory crawl. force (RTM hello) may take a few extra pages. */
    ctx->allow_downloads = 1;
    pages = slack_event_history_max_pages();
    if (pages < CATCHUP_MIN_PAGES)
        pages = CATCHUP_MIN_PAGES;
    if (force && pages < 3)
        pages = 3;
    if (pages > SLACK_HISTORY_MAX_PAGES_SOFT)
        pages = SLACK_HISTORY_MAX_PAGES_SOFT;
    ctx->max_pages = pages;

    channel->history_state = 2;
    channel->last_history_catchup = time(NULL);

    if (!slack_event_history_request(workspace, ctx, NULL, NULL, oldest))
    {
        channel->history_state = 3;
        slack_event_history_ctx_free(ctx);
        free(max_ts);
        return;
    }
    free(max_ts);
}

/* Background history: one page, no file downloads (rate / multi budget). */
static void
slack_event_fetch_history_background(struct t_weeslack_workspace *workspace,
                                      struct t_slack_channel *channel)
{
    if (!workspace || !channel)
        return;
    if (channel->history_state == 3 || channel->history_state == 2)
        return;
    if (channel->type == SLACK_CHANNEL_TYPE_THREAD)
        return;
    slack_event_history_start(workspace, channel, 0, 1, 0, 0);
}

void
slack_event_fetch_history_force(struct t_weeslack_workspace *workspace,
                                 struct t_slack_channel *channel)
{
    int pages;

    if (!workspace || !channel)
        return;

    channel->history_state = 0;
    channel->history_retries = 0;
    channel->last_history_catchup = 0;

    /*
     * Explicit user request: dig deeper than lazy focus. dig_older=1 pages
     * before the cache tip (latest=min_ts) when LMDB is warm. After dig
     * repaint, catch-up also pulls messages newer than the tip.
     * Still deferred so /cslack loadhistory is not mid-command when painting.
     */
    pages = slack_event_history_max_pages();
    if (pages < SLACK_HISTORY_FORCE_MIN_PAGES)
        pages = SLACK_HISTORY_FORCE_MIN_PAGES;
    if (pages > SLACK_HISTORY_MAX_PAGES_SOFT)
        pages = SLACK_HISTORY_MAX_PAGES_SOFT;

    /* allow_downloads=1: batched prep + inline /icat (seed, dig-older, API). */
    if (channel->type == SLACK_CHANNEL_TYPE_THREAD)
        slack_event_history_start_deferred(workspace, channel, 1, pages, 1, 0);
    else
        slack_event_history_start_deferred(workspace, channel, 0, pages, 1, 1);
}

void
slack_event_fetch_replies(struct t_weeslack_workspace *workspace,
                           struct t_slack_channel *thread)
{
    if (!workspace || !thread)
        return;
    if (thread->history_state == 3 || thread->history_state == 2)
        return;
    /* Thread open: same batched prep + immediate /icat as channel history. */
    slack_event_history_start(workspace, thread, 1, 0, 1, 0);
}

/* ============================================================
 * Users (needed before history so nicks resolve)
 * ============================================================ */

static void
slack_event_cache_user_hydrate_cb(struct json_object *user_json, void *data)
{
    struct t_weeslack_workspace *workspace = data;
    struct json_object *id_obj, *name_obj;
    const char *uid = NULL, *uname = NULL;
    struct t_slack_user *user;

    if (!workspace || !user_json)
        return;
    if (json_object_object_get_ex(user_json, "id", &id_obj))
        uid = json_object_get_string(id_obj);
    if (json_object_object_get_ex(user_json, "name", &name_obj))
        uname = json_object_get_string(name_obj);
    if (!uid || !uid[0])
        return;
    if (!uname || !uname[0])
        uname = uid;

    user = slack_user_new(uid, uname, workspace);
    if (user)
    {
        slack_user_update(user, user_json);
        if (user->is_bot || user->is_app_user)
        {
            struct t_slack_bot *bot = slack_bot_new(uid, uname, workspace);
            if (bot)
                slack_bot_update(bot, user_json);
        }
    }
}

static void
slack_event_cache_emoji_hydrate_cb(const char *name, const char *value,
                                    void *data)
{
    struct t_weeslack_workspace *workspace = data;

    if (workspace && name && value)
        slack_custom_emoji_add(workspace, name, value);
}

/* Seed users + custom emoji from LMDB before API refresh. */
static void
slack_event_hydrate_directory_cache(struct t_weeslack_workspace *workspace)
{
    int nu, ne;

    if (!workspace || !slack_cache_ready(workspace))
        return;

    nu = slack_cache_foreach_user(workspace, slack_event_cache_user_hydrate_cb,
                                   workspace);
    ne = slack_cache_foreach_emoji(workspace, slack_event_cache_emoji_hydrate_cb,
                                    workspace);
    if (nu > 0 || ne > 0)
    {
        SLACK_WS_PRINTF(workspace,
                        "%sweeslack: hydrated from cache (%d users, %d emoji)",
                        weechat_prefix("network"), nu, ne);
    }
}

static void
slack_event_users_cb(struct t_weeslack_workspace *workspace,
                     int return_code, const char *output,
                     void *user_data)
{
    int page = 0;

    if (user_data)
        page = (int)(intptr_t)user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: users.list failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        slack_event_fetch_bots(workspace);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
    {
        slack_event_fetch_bots(workspace);
        return;
    }

    if (slack_api_check_error(workspace, json, "users.list"))
    {
        json_object_put(json);
        slack_event_fetch_bots(workspace);
        return;
    }

    /* Full refresh: wipe user DBI on first page, then rewrite. */
    if (page == 0 && slack_cache_ready(workspace))
        slack_cache_clear_users(workspace);

    struct json_object *members_obj;
    if (json_object_object_get_ex(json, "members", &members_obj))
    {
        int count = json_object_array_length(members_obj);
        for (int i = 0; i < count; i++)
        {
            struct json_object *u_obj = json_object_array_get_idx(members_obj, i);
            struct json_object *id_obj, *name_obj;
            const char *uid = NULL;
            const char *uname = NULL;

            if (json_object_object_get_ex(u_obj, "id", &id_obj))
                uid = json_object_get_string(id_obj);
            if (json_object_object_get_ex(u_obj, "name", &name_obj))
                uname = json_object_get_string(name_obj);

            if (!uid || !uid[0])
                continue;
            if (!uname || !uname[0])
                uname = uid;

            struct t_slack_user *user = slack_user_new(uid, uname, workspace);
            if (user)
            {
                slack_user_update(user, u_obj);
                /*
                 * wee-slack put is_bot members in team.bots, not team.users.
                 * Keep a SlackUser record for message resolution, but also
                 * register a bot entry and leave nicklist filtering to
                 * slack_user_hide_from_nicklist().
                 */
                if (user->is_bot || user->is_app_user)
                {
                    struct t_slack_bot *bot = slack_bot_new(uid, uname, workspace);
                    if (bot)
                        slack_bot_update(bot, u_obj);
                }
            }
            slack_cache_put_user(workspace, u_obj);
        }
    }

    /* paginate (capped) so large workspaces do not stampede */

    {
        const char *next_cursor = NULL;
        struct json_object *meta, *cursor_obj;
        int page = 0;

        if (user_data)
            page = (int)(intptr_t)user_data;

        if (json_object_object_get_ex(json, "response_metadata", &meta) &&
            json_object_object_get_ex(meta, "next_cursor", &cursor_obj))
        {
            next_cursor = json_object_get_string(cursor_obj);
            if (next_cursor && !next_cursor[0])
                next_cursor = NULL;
        }

        if (next_cursor && page + 1 < SLACK_USERS_MAX_PAGES)
        {
            char *cursor_copy = strdup(next_cursor);
            json_object_put(json);

            if (cursor_copy)
            {
                struct json_object *params = json_object_new_object();
                json_object_object_add(params, "limit",
                                       json_object_new_int(200));
                json_object_object_add(params, "cursor",
                                       json_object_new_string(cursor_copy));
                free(cursor_copy);
                slack_http_request_new(
                    workspace, "users.list", params,
                    slack_event_users_cb,
                    (void *)(intptr_t)(page + 1));
                json_object_put(params);
            }
            else
                slack_event_fetch_bots(workspace);
            return;
        }
    }

    json_object_put(json);

    {
        int total = 0;
        struct t_slack_user *u;
        for (u = slack_user_list_global(); u; u = u->next)
            total++;
        SLACK_WS_PRINTF(workspace, "%sweeslack: loaded %d users",
                        weechat_prefix("network"), total);
    }

    /* Drop bots/apps/slackbot that may already be on nicklists */
    slack_buffer_purge_hidden_nicks();

    /* Presence subscription once we know the user directory */
    if (workspace->connected)
        slack_event_presence_subscribe(workspace);

    slack_event_fetch_bots(workspace);
}

void
slack_event_fetch_users(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;

    /* Instant nicks/emoji from LMDB while users.list is in flight. */
    slack_event_hydrate_directory_cache(workspace);

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "limit", json_object_new_int(200));

    /* user_data = page index for cap */
    slack_http_request_new(workspace, "users.list", params,
                           slack_event_users_cb, (void *)(intptr_t)0);

    json_object_put(params);
}

/* ============================================================
 * Bots directory
 * ============================================================ */

static void
slack_event_bots_cb(struct t_weeslack_workspace *workspace,
                    int return_code, const char *output,
                    void *user_data)
{
    (void) user_data;

    if (return_code == 0 && output)
    {
        struct json_object *json = slack_json_decode(output);
        if (json)
        {
            struct json_object *ok_obj, *err_obj;
            int ok = 0;
            const char *err = NULL;

            if (json_object_object_get_ex(json, "ok", &ok_obj))
                ok = json_object_get_boolean(ok_obj);
            if (json_object_object_get_ex(json, "error", &err_obj))
                err = json_object_get_string(err_obj);

            if (ok)
            {
                struct json_object *bots_obj;
                int loaded = 0;
                if (json_object_object_get_ex(json, "bots", &bots_obj))
                {
                    int count = json_object_array_length(bots_obj);
                    for (int i = 0; i < count; i++)
                    {
                        struct json_object *b = json_object_array_get_idx(bots_obj, i);
                        struct json_object *id_obj, *name_obj;
                        const char *bid = NULL, *bname = NULL;
                        if (json_object_object_get_ex(b, "id", &id_obj))
                            bid = json_object_get_string(id_obj);
                        if (json_object_object_get_ex(b, "name", &name_obj))
                            bname = json_object_get_string(name_obj);
                        if (!bid)
                            continue;
                        struct t_slack_bot *bot = slack_bot_new(
                            bid, bname && bname[0] ? bname : bid, workspace);
                        if (bot)
                        {
                            slack_bot_update(bot, b);
                            if (bname && bname[0])
                            {
                                free(bot->username);
                                bot->username = strdup(bname);
                            }
                            loaded++;
                        }
                    }
                }
                SLACK_WS_PRINTF(workspace, "%sweeslack: loaded %d bots",
                                weechat_prefix("network"), loaded);
            }
            else if (err && strcmp(err, "unknown_method") != 0 &&
                     strcmp(err, "not_allowed_token_type") != 0)
            {
                slack_api_check_error(workspace, json, "bots.list");
            }
            json_object_put(json);
        }
    }

    /* Bootstrap path: emoji.list then usergroups → channels (via non-NULL
     * user_data on the emoji callback). */
    slack_http_request_new(workspace, "emoji.list", NULL,
                           slack_event_emoji_cb, (void *)1);
}

void
slack_event_fetch_bots(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;

    /* bots.list is often missing on user tokens — skip noise, continue chain */
    slack_http_request_new(workspace, "bots.list", NULL,
                           slack_event_bots_cb, NULL);
}

static void
slack_event_emoji_cb(struct t_weeslack_workspace *workspace,
                     int return_code, const char *output,
                     void *user_data)
{
    /* user_data non-NULL = continue connect bootstrap (usergroups → channels).
     * emoji_changed / manual refresh must pass NULL so we do not re-list
     * conversations and recreate buffers. */
    int bootstrap = (user_data != NULL);

    if (return_code == 0 && output)
    {
        struct json_object *json = slack_json_decode(output);
        if (json)
        {
            struct json_object *ok_obj, *emoji_obj;
            int ok = 0;
            if (json_object_object_get_ex(json, "ok", &ok_obj))
                ok = json_object_get_boolean(ok_obj);
            if (ok && json_object_object_get_ex(json, "emoji", &emoji_obj))
            {
                struct json_object_iterator it, end;
                int n = 0;

                slack_custom_emoji_clear_workspace(workspace);
                if (slack_cache_ready(workspace))
                    slack_cache_clear_emoji(workspace);
                it = json_object_iter_begin(emoji_obj);
                end = json_object_iter_end(emoji_obj);
                while (!json_object_iter_equal(&it, &end))
                {
                    const char *name = json_object_iter_peek_name(&it);
                    struct json_object *val = json_object_iter_peek_value(&it);
                    const char *v = json_object_get_string(val);
                    if (name && v)
                    {
                        slack_custom_emoji_add(workspace, name, v);
                        slack_cache_put_emoji(workspace, name, v);
                        n++;
                    }
                    json_object_iter_next(&it);
                }
                SLACK_WS_PRINTF(workspace, "%sweeslack: loaded %d custom emoji",
                                weechat_prefix("network"), n);
            }
            json_object_put(json);
        }
    }

    if (bootstrap)
        slack_event_fetch_usergroups(workspace);
}

void
slack_event_fetch_emoji(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;
    /* Refresh only — do not re-enter connect bootstrap. */
    slack_http_request_new(workspace, "emoji.list", NULL,
                           slack_event_emoji_cb, NULL);
}

/* ============================================================
 * User groups
 * ============================================================ */

static void
slack_event_usergroups_cb(struct t_weeslack_workspace *workspace,
                          int return_code, const char *output,
                          void *user_data)
{
    (void) user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: usergroups.list failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        slack_event_fetch_channels(workspace);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
    {
        slack_event_fetch_channels(workspace);
        return;
    }

    if (slack_api_check_error(workspace, json, "usergroups.list"))
    {
        json_object_put(json);
        /* non-fatal: continue without groups */
        slack_event_fetch_channels(workspace);
        return;
    }

    int loaded = 0;
    struct json_object *groups_obj;
    if (json_object_object_get_ex(json, "usergroups", &groups_obj))
    {
        int count = json_object_array_length(groups_obj);
        for (int i = 0; i < count; i++)
        {
            struct json_object *g = json_object_array_get_idx(groups_obj, i);
            struct json_object *id_obj, *name_obj;
            const char *gid = NULL;
            const char *gname = NULL;

            if (json_object_object_get_ex(g, "id", &id_obj))
                gid = json_object_get_string(id_obj);
            if (json_object_object_get_ex(g, "name", &name_obj))
                gname = json_object_get_string(name_obj);
            if (!gid)
                continue;

            struct t_slack_subteam *st = slack_subteam_new(
                gid, gname && gname[0] ? gname : gid, workspace);
            if (st)
            {
                slack_subteam_update(st, g);
                /* API uses "users" array; update also handles "members" */
                {
                    struct json_object *users_obj;
                    if (json_object_object_get_ex(g, "users", &users_obj) &&
                        json_object_is_type(users_obj, json_type_array))
                    {
                        int uc = json_object_array_length(users_obj);
                        char **members = calloc((size_t)uc, sizeof(char *));
                        int j;
                        if (members)
                        {
                            for (j = 0; j < st->members_count; j++)
                                free(st->members[j]);
                            free(st->members);
                            for (j = 0; j < uc; j++)
                            {
                                struct json_object *u =
                                    json_object_array_get_idx(users_obj, j);
                                const char *uid = json_object_get_string(u);
                                members[j] = uid ? strdup(uid) : NULL;
                            }
                            st->members = members;
                            st->members_count = uc;
                        }
                    }
                }
                slack_subteam_set_member_flag(st, workspace->my_user_id);
                loaded++;
            }
        }
    }

    json_object_put(json);

    SLACK_WS_PRINTF(workspace, "%sweeslack: loaded %d user groups",
                    weechat_prefix("network"), loaded);

    slack_event_apply_highlight_words(workspace);
    slack_event_fetch_channels(workspace);
}

void
slack_event_fetch_usergroups(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;

    struct json_object *params = json_object_new_object();
    /* include_users so we can set is_member for highlight_words */
    json_object_object_add(params, "include_users",
                           json_object_new_boolean(1));
    json_object_object_add(params, "include_disabled",
                           json_object_new_boolean(0));

    slack_http_request_new(workspace, "usergroups.list", params,
                           slack_event_usergroups_cb, NULL);
    json_object_put(params);
}

struct t_slack_usergroup_users_ctx
{
    char *handle;
    struct t_gui_buffer *buffer;
};

static void
slack_event_usergroup_users_cb(struct t_weeslack_workspace *workspace,
                                int return_code, const char *output,
                                void *user_data)
{
    struct t_slack_usergroup_users_ctx *ctx = user_data;
    struct json_object *json, *users_obj;
    struct t_gui_buffer *out;
    int i, n, count;

    out = (ctx && ctx->buffer) ? ctx->buffer : NULL;

    if (return_code != 0 || !output)
    {
        weechat_printf(out, "%sweeslack: usergroups.users.list failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        goto done;
    }

    json = slack_json_decode(output);
    if (!json)
        goto done;

    if (slack_api_check_error(workspace, json, "usergroups.users.list"))
    {
        json_object_put(json);
        goto done;
    }

    if (!json_object_object_get_ex(json, "users", &users_obj) ||
        !json_object_is_type(users_obj, json_type_array))
    {
        weechat_printf(out, "%sweeslack: usergroup %s: no users",
                        weechat_prefix("network"),
                        (ctx && ctx->handle) ? ctx->handle : "?");
        json_object_put(json);
        goto done;
    }

    count = json_object_array_length(users_obj);
    weechat_printf(out, "%susergroup %s%s%s — %d member%s:",
                    weechat_prefix("network"),
                    weechat_color("green"),
                    (ctx && ctx->handle) ? ctx->handle : "?",
                    weechat_color("reset"),
                    count, count == 1 ? "" : "s");

    n = 0;
    for (i = 0; i < count; i++)
    {
        struct json_object *uid_obj = json_object_array_get_idx(users_obj, i);
        const char *uid;
        struct t_slack_user *user;
        const char *disp;

        if (!uid_obj)
            continue;
        uid = json_object_get_string(uid_obj);
        if (!uid || !uid[0])
            continue;
        user = slack_user_search(uid);
        disp = user ? slack_user_best_name(user) : uid;
        weechat_printf(out, "  %s%s%s (%s)",
                        weechat_color("cyan"),
                        disp ? disp : uid,
                        weechat_color("reset"),
                        uid);
        n++;
    }
    if (n == 0)
        weechat_printf(out, "  (empty)");

    json_object_put(json);

done:
    if (ctx)
    {
        free(ctx->handle);
        free(ctx);
    }
}

void
slack_event_usergroup_list_users(struct t_weeslack_workspace *workspace,
                                  const char *handle_or_id,
                                  struct t_gui_buffer *buffer)
{
    struct t_slack_subteam *st;
    struct t_slack_usergroup_users_ctx *ctx;
    const char *key;
    char handle_buf[128];
    const char *ug_id = NULL;
    struct json_object *params;

    if (!workspace || !handle_or_id || !handle_or_id[0])
        return;

    key = handle_or_id;
    if (key[0] == '@')
        key++;

    /* Accept S… id or @handle / handle */
    if (key[0] == 'S')
        ug_id = key;
    else
    {
        for (st = slack_subteam_list_global(); st; st = st->next)
        {
            if (st->handle && weechat_strcasecmp(st->handle, key) == 0)
            {
                ug_id = st->id;
                break;
            }
            if (st->name && weechat_strcasecmp(st->name, key) == 0)
            {
                ug_id = st->id;
                break;
            }
        }
    }

    if (!ug_id || !ug_id[0])
    {
        weechat_printf(buffer, "%sweeslack: unknown usergroup: %s",
                        weechat_prefix("error"), handle_or_id);
        return;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return;
    if (handle_or_id[0] == '@')
        snprintf(handle_buf, sizeof(handle_buf), "%s", handle_or_id);
    else if (key[0] != 'S')
        snprintf(handle_buf, sizeof(handle_buf), "@%s", key);
    else
        snprintf(handle_buf, sizeof(handle_buf), "%s", key);
    ctx->handle = strdup(handle_buf);
    ctx->buffer = buffer;

    params = json_object_new_object();
    if (!params)
    {
        free(ctx->handle);
        free(ctx);
        return;
    }
    json_object_object_add(params, "usergroup",
                           json_object_new_string(ug_id));
    slack_http_request_new(workspace, "usergroups.users.list", params,
                           slack_event_usergroup_users_cb, ctx);
    json_object_put(params);
}

/* ============================================================
 * Channel members → nicklist (slow queue, capped pages)
 * ============================================================ */

struct t_slack_members_ctx
{
    struct t_slack_channel *channel;
    int page;
    int total;
    int unknown_lookups; /* users.info calls this members fetch (capped) */
};

/* Cap users.info for unknown member ids (wee-slack style, rate-limit safe). */


struct t_slack_userinfo_ctx
{
    char *channel_id;
    char *user_id;
};

static void slack_event_members_cb(struct t_weeslack_workspace *workspace,
                                    int return_code, const char *output,
                                    void *user_data);

static int
slack_event_members_request(struct t_weeslack_workspace *workspace,
                            struct t_slack_members_ctx *ctx,
                            const char *cursor)
{
    struct json_object *params;

    if (!workspace || !ctx || !ctx->channel)
        return 0;

    params = json_object_new_object();
    if (!params)
        return 0;

    json_object_object_add(params, "channel",
                           json_object_new_string(ctx->channel->id));
    json_object_object_add(params, "limit",
                           json_object_new_int(SLACK_MEMBERS_PAGE_SIZE));
    if (cursor && cursor[0])
        json_object_object_add(params, "cursor",
                               json_object_new_string(cursor));

    if (!slack_http_request_new_flags(workspace, "conversations.members",
                                      params, SLACK_HTTP_SLOW,
                                      slack_event_members_cb, ctx))
    {
        json_object_put(params);
        return 0;
    }
    json_object_put(params);
    return 1;
}

/*
 * Like wee-slack: only nicklist people in the known human user map.
 * Unknown member ids → users.info (slow queue); bots never get a nick.
 */
static void
slack_event_userinfo_cb(struct t_weeslack_workspace *workspace,
                        int return_code, const char *output,
                        void *user_data)
{
    struct t_slack_userinfo_ctx *ctx = user_data;
    struct json_object *json, *user_obj;
    struct t_slack_user *user;
    struct t_slack_buffer *sbuf;

    if (!ctx)
        return;

    if (return_code == 0 && output)
    {
        json = slack_json_decode(output);
        if (json && !slack_api_check_error(workspace, json, "users.info"))
        {
            if (json_object_object_get_ex(json, "user", &user_obj))
            {
                struct json_object *id_obj, *name_obj;
                const char *uid = NULL, *uname = NULL;

                if (json_object_object_get_ex(user_obj, "id", &id_obj))
                    uid = json_object_get_string(id_obj);
                if (json_object_object_get_ex(user_obj, "name", &name_obj))
                    uname = json_object_get_string(name_obj);
                if (uid)
                {
                    user = slack_user_new(uid,
                                         uname && uname[0] ? uname : uid,
                                         workspace);
                    if (user)
                    {
                        slack_user_update(user, user_obj);
                        /* wee-slack: is_bot → bots map, not users/nicklist */
                        if (user->is_bot || user->is_app_user)
                        {
                            struct t_slack_bot *bot =
                                slack_bot_new(uid,
                                              uname && uname[0] ? uname : uid,
                                              workspace);
                            if (bot)
                                slack_bot_update(bot, user_obj);
                        }
                        else if (ctx->channel_id)
                        {
                            sbuf = slack_buffer_search_by_channel(
                                ctx->channel_id);
                            if (sbuf)
                                slack_buffer_add_nick(sbuf, user);
                        }
                    }
                }
            }
        }
        if (json)
            json_object_put(json);
    }

    free(ctx->channel_id);
    free(ctx->user_id);
    free(ctx);
}

static void
slack_event_members_request_userinfo(struct t_weeslack_workspace *workspace,
                                     const char *channel_id,
                                     const char *user_id)
{
    struct t_slack_userinfo_ctx *ctx;
    struct json_object *params;

    if (!workspace || !user_id || !user_id[0])
        return;

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return;
    ctx->channel_id = channel_id ? strdup(channel_id) : NULL;
    ctx->user_id = strdup(user_id);
    if (!ctx->user_id)
    {
        free(ctx->channel_id);
        free(ctx);
        return;
    }

    params = json_object_new_object();
    json_object_object_add(params, "user", json_object_new_string(user_id));
    /* slow lane — same as members/history, avoids stampede */
    if (!slack_http_request_new_flags(workspace, "users.info", params,
                                      SLACK_HTTP_SLOW,
                                      slack_event_userinfo_cb, ctx))
    {
        free(ctx->channel_id);
        free(ctx->user_id);
        free(ctx);
    }
    json_object_put(params);
}

static void
slack_event_members_cb(struct t_weeslack_workspace *workspace,
                       int return_code, const char *output,
                       void *user_data)
{
    struct t_slack_members_ctx *ctx = user_data;
    struct t_slack_channel *channel;
    struct t_slack_buffer *sbuf;
    const char *next_cursor = NULL;

    if (!ctx)
        return;
    channel = ctx->channel;
    if (!channel)
    {
        free(ctx);
        return;
    }

    if (return_code != 0 || !output)
    {
        channel->members_loaded = 0;
        free(ctx);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
    {
        channel->members_loaded = 0;
        free(ctx);
        return;
    }

    if (slack_api_check_error(workspace, json, "conversations.members"))
    {
        channel->members_loaded = 0;
        json_object_put(json);
        free(ctx);
        return;
    }

    sbuf = slack_buffer_search_by_channel(channel->id);
    if (!sbuf)
        sbuf = channel->buffer ? slack_buffer_search(channel->buffer) : NULL;

    struct json_object *members_obj;
    if (json_object_object_get_ex(json, "members", &members_obj) && sbuf &&
        json_object_is_type(members_obj, json_type_array))
    {
        int count = json_object_array_length(members_obj);
        if (count < 0)
            count = 0;
        for (int i = 0; i < count; i++)
        {
            struct json_object *m = json_object_array_get_idx(members_obj, i);
            const char *uid = slack_json_str(m, NULL);
            struct t_slack_user *user;

            if (!uid || !uid[0])
                continue;

            /*
             * wee-slack: nicklist only from team.users (humans). Unknown ids
             * get users.info; is_bot accounts are stored as bots and never
             * nicklisted. Do not invent stubs for the roster.
             */
            user = slack_user_search_ws(workspace, uid);
            if (!user)
            {
                if (ctx->unknown_lookups < SLACK_MEMBERS_MAX_USERINFO)
                {
                    slack_event_members_request_userinfo(workspace,
                                                        channel->id, uid);
                    ctx->unknown_lookups++;
                }
                else if (ctx->unknown_lookups == SLACK_MEMBERS_MAX_USERINFO)
                {
                    ctx->unknown_lookups++;
                    SLACK_WS_PRINTF(workspace,
                                    "%sweeslack: members: userinfo cap reached, "
                                    "roster may be partial (use /cslack names)",
                                    weechat_prefix("network"));
                }
                continue;
            }
            if (slack_user_hide_from_nicklist(user))
                continue;

            slack_buffer_add_nick(sbuf, user);
            ctx->total++;
        }
    }

    {
        struct json_object *meta, *cobj;
        if (json_object_object_get_ex(json, "response_metadata", &meta) &&
            json_object_object_get_ex(meta, "next_cursor", &cobj))
        {
            next_cursor = json_object_get_string(cobj);
            if (next_cursor && !next_cursor[0])
                next_cursor = NULL;
        }
    }

    ctx->page++;

    if (next_cursor && ctx->page < slack_event_members_max_pages())
    {
        char *cursor_copy = strdup(next_cursor);
        json_object_put(json);
        if (cursor_copy &&
            slack_event_members_request(workspace, ctx, cursor_copy))
        {
            free(cursor_copy);
            return;
        }
        free(cursor_copy);
    }
    else
        json_object_put(json);

    /* members_loaded stays 1 (done / in-progress complete) */
    free(ctx);
}

void
slack_event_fetch_members(struct t_weeslack_workspace *workspace,
                           struct t_slack_channel *channel)
{
    struct t_slack_members_ctx *ctx;

    if (!workspace || !channel || !channel->id)
        return;
    if (channel->members_loaded)
        return;
    if (slack_event_in_bootstrap_quiet())
        return;

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return;
    ctx->channel = channel;
    ctx->page = 0;
    ctx->total = 0;

    channel->members_loaded = 1; /* set early to dedupe; cleared on hard fail */

    if (!slack_event_members_request(workspace, ctx, NULL))
    {
        channel->members_loaded = 0;
        free(ctx);
    }
}

void
slack_event_refresh_members(struct t_weeslack_workspace *workspace,
                            struct t_slack_channel *channel)
{
    struct t_slack_buffer *sbuf;

    if (!workspace || !channel)
        return;

    channel->members_loaded = 0;
    sbuf = slack_buffer_search_by_channel(channel->id);
    if (!sbuf && channel->buffer)
        sbuf = slack_buffer_search(channel->buffer);
    if (sbuf)
        slack_buffer_clear_nicks(sbuf);

    slack_event_fetch_members(workspace, channel);
}

/* ============================================================
 * Mark as read
 * ============================================================ */

void
slack_event_mark_read(struct t_weeslack_workspace *workspace,
                       struct t_slack_channel *channel)
{
    char *ts_str = NULL;

    if (!workspace || !channel || !channel->id)
        return;

    if (channel->messages)
        ts_str = slack_ts_to_string(channel->messages->ts);
    else if (!slack_ts_is_empty(channel->last_read))
        ts_str = slack_ts_to_string(channel->last_read);

    if (!ts_str || !ts_str[0])
    {
        free(ts_str);
        /* no messages yet — still clear local hotlist */
        if (channel->buffer)
            slack_buffer_clear_hotlist(channel->buffer);
        channel->unread_count = 0;
        return;
    }

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel->id));
    json_object_object_add(params, "ts",
                           json_object_new_string(ts_str));
    free(ts_str);

    /* low priority; dropped entirely while API is cooling down */
    slack_http_request_new_flags(workspace, "conversations.mark", params,
                                 SLACK_HTTP_MARK, NULL, NULL);
    json_object_put(params);

    channel->unread_count = 0;
    if (channel->buffer)
        slack_buffer_clear_hotlist(channel->buffer);
}

/* ============================================================
 * Channel list (auto-create buffers on connect)
 * ============================================================ */

static void
slack_event_channels_cb(struct t_weeslack_workspace *workspace,
                         int return_code, const char *output,
                         void *user_data)
{
    (void) user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: conversations.list failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
        return;

    if (slack_api_check_error(workspace, json, "conversations.list"))
    {
        json_object_put(json);
        return;
    }

    struct json_object *channels_obj;
    if (json_object_object_get_ex(json, "channels", &channels_obj))
    {
        int count = json_object_array_length(channels_obj);
        int created = 0;

        for (int i = 0; i < count; i++)
        {
            struct json_object *ch_obj = json_object_array_get_idx(channels_obj, i);

            struct json_object *id_obj, *name_obj, *is_member_obj;
            struct json_object *is_im_obj, *is_group_obj, *is_private_obj;
            struct json_object *is_mpim_obj, *user_obj;
            const char *ch_id = NULL;
            const char *ch_name = NULL;
            char name_fallback[128];
            int is_member = 0;
            int is_im = 0;

            if (json_object_object_get_ex(ch_obj, "id", &id_obj))
                ch_id = json_object_get_string(id_obj);
            if (json_object_object_get_ex(ch_obj, "name", &name_obj))
                ch_name = json_object_get_string(name_obj);
            if (json_object_object_get_ex(ch_obj, "is_member", &is_member_obj))
                is_member = json_object_get_boolean(is_member_obj);

            if (json_object_object_get_ex(ch_obj, "is_im", &is_im_obj))
                is_im = json_object_get_boolean(is_im_obj);

            /* IMs have no "name" — resolve peer user id via users directory */
            if (is_im && json_object_object_get_ex(ch_obj, "user", &user_obj))
            {
                const char *peer_id = json_object_get_string(user_obj);
                struct t_slack_user *peer = peer_id
                    ? slack_user_search(peer_id) : NULL;
                const char *pretty = peer ? slack_user_best_name(peer) : NULL;

                if (pretty && pretty[0])
                    snprintf(name_fallback, sizeof(name_fallback), "%s", pretty);
                else if (peer_id && peer_id[0])
                    snprintf(name_fallback, sizeof(name_fallback), "%s", peer_id);
                else
                    name_fallback[0] = '\0';

                if (name_fallback[0])
                    ch_name = name_fallback;
            }

            if (!ch_id || !ch_name || !ch_name[0])
                continue;

            /* Open DMs/MPIMs are always "member" conversations */
            if (is_im)
                is_member = 1;
            if (json_object_object_get_ex(ch_obj, "is_mpim", &is_mpim_obj) &&
                json_object_get_boolean(is_mpim_obj))
                is_member = 1;

            /* determine channel type */
            enum slack_channel_type type = SLACK_CHANNEL_TYPE_CHANNEL;

            if (is_im)
            {
                type = SLACK_CHANNEL_TYPE_DM;
            }
            else if (json_object_object_get_ex(ch_obj, "is_mpim", &is_mpim_obj) &&
                     json_object_get_boolean(is_mpim_obj))
            {
                type = SLACK_CHANNEL_TYPE_MPDM;
            }
            else if ((json_object_object_get_ex(ch_obj, "is_group", &is_group_obj) &&
                      json_object_get_boolean(is_group_obj)) ||
                     (json_object_object_get_ex(ch_obj, "is_private", &is_private_obj) &&
                      json_object_get_boolean(is_private_obj)))
            {
                type = SLACK_CHANNEL_TYPE_GROUP;
            }

            struct t_slack_channel *channel = slack_channel_new(ch_id, ch_name, type);

            if (channel)
            {
                slack_channel_set_workspace(channel, workspace);
                slack_channel_update(channel, ch_obj);
                if (is_member)
                    channel->is_member = 1;

                /* refresh DM display name (channel may already exist from earlier) */
                if (is_im && ch_name && ch_name[0] &&
                    (!channel->name || strcmp(channel->name, ch_name) != 0))
                {
                    free(channel->name);
                    channel->name = strdup(ch_name);
                    if (channel->buffer)
                    {
                        weechat_buffer_set(channel->buffer, "short_name", ch_name);
                        weechat_buffer_set(channel->buffer, "localvar_set_channel",
                                           ch_name);
                    }
                }

                if (is_member && !channel->buffer)
                {
                    struct t_slack_buffer *sbuf = slack_buffer_new(workspace, channel);
                    if (sbuf)
                        created++;
                    else
                        SLACK_WS_PRINTF(workspace,
                                        "%sweeslack: failed to create buffer for #%s",
                                        weechat_prefix("error"), ch_name);
                }
            }
        }

        SLACK_WS_PRINTF(workspace, "%sweeslack: loaded %d channels (%d buffers created)",
                        weechat_prefix("network"), count, created);
        /* ignore buffer_switch history storms while buffers settle */
        slack_event_bootstrap_quiet(8);
        /* Optional: queue history after quiet (look.background_load_all_history) */
        slack_event_schedule_background_history(workspace);
    }

    {
        const char *next_cursor = NULL;
        struct json_object *meta, *cursor_obj;
        if (json_object_object_get_ex(json, "response_metadata", &meta) &&
            json_object_object_get_ex(meta, "next_cursor", &cursor_obj))
        {
            next_cursor = json_object_get_string(cursor_obj);
            if (next_cursor && !next_cursor[0])
                next_cursor = NULL;
        }

        if (next_cursor)
        {
            char *cursor_copy = strdup(next_cursor);
            json_object_put(json);
            if (cursor_copy)
            {
                struct json_object *params = json_object_new_object();
                json_object_object_add(params, "types",
                    json_object_new_string(
                        "public_channel,private_channel,mpim,im"));
                json_object_object_add(params, "exclude_archived",
                                       json_object_new_boolean(1));
                json_object_object_add(params, "limit",
                                       json_object_new_int(200));
                json_object_object_add(params, "cursor",
                                       json_object_new_string(cursor_copy));
                free(cursor_copy);
                slack_http_request_new(workspace, "conversations.list", params,
                                       slack_event_channels_cb, NULL);
                json_object_put(params);
            }
            return;
        }
    }

    json_object_put(json);

    /* After all channel pages: apply Slack mute prefs to buffers */
    slack_event_load_mute_prefs(workspace);
}

static void
slack_event_channel_info_cb(struct t_weeslack_workspace *workspace,
                             int return_code, const char *output,
                             void *user_data)
{
    char *channel_id = user_data;
    struct t_slack_channel *channel;
    struct json_object *json, *ch_obj;

    if (!channel_id)
        return;

    channel = slack_channel_search(channel_id);
    free(channel_id);

    if (return_code != 0 || !output || !channel)
        return;

    json = slack_json_decode(output);
    if (!json)
        return;

    if (slack_api_check_error(workspace, json, "conversations.info"))
    {
        json_object_put(json);
        return;
    }

    channel->info_fetched = 1;
    if (json_object_object_get_ex(json, "channel", &ch_obj))
        slack_channel_update(channel, ch_obj);

    json_object_put(json);
}

void
slack_event_fetch_channel_info(struct t_weeslack_workspace *workspace,
                                struct t_slack_channel *channel)
{
    struct json_object *params;
    char *id_copy;

    if (!workspace || !channel || !channel->id)
        return;
    if (channel->info_fetched)
        return;
    if (channel->type == SLACK_CHANNEL_TYPE_THREAD)
        return;

    /* Mark early so buffer_switch does not stampede info requests */
    channel->info_fetched = 1;

    id_copy = strdup(channel->id);
    if (!id_copy)
        return;

    params = json_object_new_object();
    if (!params)
    {
        free(id_copy);
        channel->info_fetched = 0;
        return;
    }
    json_object_object_add(params, "channel",
                           json_object_new_string(channel->id));
    /* slow queue — not urgent relative to history */
    slack_http_request_new_flags(workspace, "conversations.info", params,
                                  SLACK_HTTP_SLOW,
                                  slack_event_channel_info_cb, id_copy);
    json_object_put(params);
}

void
slack_event_fetch_channels(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "types",
                           json_object_new_string("public_channel,private_channel,mpim,im"));
    json_object_object_add(params, "exclude_archived",
                           json_object_new_boolean(1));
    json_object_object_add(params, "limit",
                           json_object_new_int(200));

    slack_http_request_new(workspace, "conversations.list", params,
                           slack_event_channels_cb, NULL);

    json_object_put(params);
}

/* ============================================================
 * Typing notifications
 * ============================================================ */

void
slack_event_send_typing(struct t_weeslack_workspace *workspace,
                         const char *channel_id)
{
    if (!workspace || !workspace->ws || !workspace->ws->connected)
        return;

    if (!channel_id)
        return;

    struct json_object *msg = json_object_new_object();
    json_object_object_add(msg, "type", json_object_new_string("typing"));
    json_object_object_add(msg, "channel", json_object_new_string(channel_id));

    slack_ws_send(workspace->ws, msg);

    json_object_put(msg);
}

/* ============================================================
 * Send message
 * ============================================================ */

static void
slack_event_send_message_cb(struct t_weeslack_workspace *workspace,
                             int return_code, const char *output,
                             void *user_data)
{
    (void) workspace;
    (void) user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: failed to send message (rc=%d)",
                        weechat_prefix("error"), return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
        return;

    slack_api_check_error(workspace, json, "chat.postMessage");

    json_object_put(json);
}

/* Map WeeChat underline (0x1f) to Slack marker (default _), strip IRC bold. */
static char *
slack_event_map_outgoing_format(const char *text)
{
    const char *map;
    char *out;
    size_t i, j, len;

    if (!text)
        return strdup("");
    len = strlen(text);
    out = malloc(len + 1);
    if (!out)
        return NULL;
    map = weechat_config_string(weeslack_config.map_underline_to);
    if (!map || !map[0])
        map = "_";
    for (i = 0, j = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)text[i];
        if (c == 0x1f) /* underline → Slack italic/bold marker */
            out[j++] = map[0];
        else if (c == 0x02) /* bold → * */
            out[j++] = '*';
        else if (c == 0x1d) /* italic → _ */
            out[j++] = '_';
        else
            out[j++] = (char)c;
    }
    out[j] = '\0';
    return out;
}

void
slack_event_send_message(struct t_weeslack_workspace *workspace,
                          const char *channel_id,
                          const char *text,
                          const char *thread_ts)
{
    struct json_object *params;
    char *mapped;
    /* Monotonic RTM transaction id (connection-local; single-threaded). */
    static int ws_msg_id = 0;

    if (!workspace || !channel_id || !text || !text[0])
        return;

    mapped = slack_event_map_outgoing_format(text);

    /*
     * Prefer RTM WebSocket send (same as Python wee-slack). Messages go out
     * as the authenticated user. chat.postMessage with the classic wee-slack
     * app/token often shows as "wee-slack APP" in Slack clients.
     */
    if (workspace->ws && workspace->ws->connected &&
        workspace->ws->handshake_done)
    {
        struct json_object *msg = json_object_new_object();

        if (!msg)
        {
            free(mapped);
            return;
        }

        if (ws_msg_id >= 0x7ffffffe)
            ws_msg_id = 0;
        ws_msg_id++;

        json_object_object_add(msg, "id", json_object_new_int(ws_msg_id));
        json_object_object_add(msg, "type", json_object_new_string("message"));
        json_object_object_add(msg, "channel",
                               json_object_new_string(channel_id));
        json_object_object_add(msg, "text",
                               json_object_new_string(mapped ? mapped : text));
        if (workspace->my_user_id && workspace->my_user_id[0])
        {
            json_object_object_add(msg, "user",
                                   json_object_new_string(workspace->my_user_id));
        }
        if (thread_ts && thread_ts[0])
        {
            json_object_object_add(msg, "thread_ts",
                                   json_object_new_string(thread_ts));
        }

        if (slack_ws_send(workspace->ws, msg) != WEECHAT_RC_OK)
        {
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: failed to send message over RTM",
                            weechat_prefix("error"));
        }
        json_object_put(msg);
        free(mapped);
        return;
    }

    /* Fallback when RTM is down (reconnect race, etc.). */
    params = json_object_new_object();
    if (!params)
    {
        free(mapped);
        return;
    }
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "text",
                           json_object_new_string(mapped ? mapped : text));
    /* Classic apps: post as the authed user, not the app bot. */
    json_object_object_add(params, "as_user", json_object_new_boolean(1));

    if (thread_ts && thread_ts[0])
    {
        json_object_object_add(params, "thread_ts",
                               json_object_new_string(thread_ts));
    }

    slack_http_request_new(workspace, "chat.postMessage", params,
                           slack_event_send_message_cb, NULL);

    json_object_put(params);
    free(mapped);
}

/* ============================================================
 * File upload (getUploadURLExternal → PUT → completeUploadExternal)
 * ============================================================ */

struct t_slack_upload_ctx
{
    struct t_weeslack_workspace *workspace;
    char *channel_id;
    char *file_path;
    char *thread_ts;
    char *filename;
    char *file_id;
    char *upload_url;
    long length;
};

/* Expand leading ~/ or bare ~ using $HOME. ~user is left unchanged. */
static char *
slack_event_expand_path(const char *path)
{
    const char *home;
    size_t home_len, rest_len;
    char *out;

    if (!path || !path[0])
        return NULL;
    if (path[0] != '~' || (path[1] != '\0' && path[1] != '/'))
        return strdup(path);

    home = getenv("HOME");
    if (!home || !home[0])
        return strdup(path);

    home_len = strlen(home);
    rest_len = strlen(path + 1); /* "" or "/..." */
    out = malloc(home_len + rest_len + 1);
    if (!out)
        return NULL;
    memcpy(out, home, home_len);
    memcpy(out + home_len, path + 1, rest_len + 1);
    return out;
}

static void
slack_event_upload_ctx_free(struct t_slack_upload_ctx *ctx)
{
    if (!ctx)
        return;
    free(ctx->channel_id);
    free(ctx->file_path);
    free(ctx->thread_ts);
    free(ctx->filename);
    free(ctx->file_id);
    free(ctx->upload_url);
    free(ctx);
}

/* Prefer the channel buffer so the user sees status where they typed /upload. */
static struct t_gui_buffer *
slack_event_upload_buffer(const struct t_slack_upload_ctx *ctx)
{
    struct t_slack_channel *ch;

    if (ctx && ctx->channel_id && ctx->channel_id[0])
    {
        ch = slack_channel_search(ctx->channel_id);
        if (ch && ch->buffer)
            return ch->buffer;
    }
    if (ctx && ctx->workspace && ctx->workspace->server_buffer)
        return ctx->workspace->server_buffer;
    return NULL;
}

static void
slack_event_upload_printf(const struct t_slack_upload_ctx *ctx,
                          int is_error, const char *fmt, ...)
{
    struct t_gui_buffer *buf;
    va_list ap;
    char msg[1024];
    int n;

    if (!fmt)
        return;

    va_start(ap, fmt);
    n = vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    if (n < 0)
        return;

    buf = slack_event_upload_buffer(ctx);
    weechat_printf(buf, "%sweeslack: %s",
                   is_error ? weechat_prefix("error")
                            : weechat_prefix("network"),
                   msg);
}

static void
slack_event_upload_complete_cb(struct t_weeslack_workspace *workspace,
                                int return_code, const char *output,
                                void *user_data)
{
    struct t_slack_upload_ctx *ctx = user_data;
    struct json_object *json;
    const char *name;
    char size_buf[32];

    (void) workspace;

    if (!ctx)
        return;

    name = (ctx->filename && ctx->filename[0]) ? ctx->filename : "file";

    if (return_code != 0 || !output)
    {
        slack_event_upload_printf(ctx, 1,
                                  "upload failed (complete HTTP rc=%d)",
                                  return_code);
        slack_event_upload_ctx_free(ctx);
        return;
    }

    json = slack_json_decode(output);
    if (!json)
    {
        slack_event_upload_printf(ctx, 1,
                                  "upload failed (invalid complete response)");
        slack_event_upload_ctx_free(ctx);
        return;
    }

    if (slack_api_check_error(workspace, json, "files.completeUploadExternal"))
    {
        /* check_error already logged API error on server; mirror on channel */
        struct json_object *error_obj;
        const char *err = "unknown";

        if (json_object_object_get_ex(json, "error", &error_obj))
            err = json_object_get_string(error_obj);
        slack_event_upload_printf(ctx, 1, "upload of %s failed: %s",
                                  name, err ? err : "unknown");
        json_object_put(json);
        slack_event_upload_ctx_free(ctx);
        return;
    }

    slack_format_bytes(size_buf, sizeof(size_buf), ctx->length);

    /*
     * Status line only — RTM paints the chat [file] line.
     * Local /icat once; mark file id so RTM auto-download still saves a copy
     * but skips a second Kitty preview.
     */
    {
        struct json_object *files_obj = NULL, *f0 = NULL, *url_obj = NULL;
        struct json_object *id_obj = NULL;
        struct t_gui_buffer *buf;
        const char *permalink = NULL;
        const char *fid = ctx->file_id;

        if (json_object_object_get_ex(json, "files", &files_obj) &&
            json_object_is_type(files_obj, json_type_array) &&
            json_object_array_length(files_obj) > 0)
        {
            f0 = json_object_array_get_idx(files_obj, 0);
            if (f0)
            {
                if (json_object_object_get_ex(f0, "permalink", &url_obj))
                    permalink = json_object_get_string(url_obj);
                if (json_object_object_get_ex(f0, "id", &id_obj))
                {
                    const char *rid = json_object_get_string(id_obj);
                    if (rid && rid[0])
                        fid = rid;
                }
            }
        }

        if (fid && fid[0])
            slack_event_remember_self_upload(fid);

        slack_event_upload_printf(ctx, 0, "uploaded %s (%s)%s%s",
                                  name, size_buf,
                                  (permalink && permalink[0]) ? " — " : "",
                                  (permalink && permalink[0]) ? permalink : "");

        buf = slack_event_upload_buffer(ctx);
        if (buf && ctx->file_path && ctx->file_path[0])
            slack_event_try_icat_preview(buf, ctx->file_path, NULL);
    }

    json_object_put(json);
    slack_event_upload_ctx_free(ctx);
}

static void
slack_event_upload_put_done(void *user_data, int ok, long http_code)
{
    struct t_slack_upload_ctx *ctx = user_data;
    struct json_object *params, *files_arr, *file_obj;

    if (!ctx)
        return;

    if (!ok)
    {
        slack_event_upload_printf(ctx, 1, "upload PUT failed (HTTP %ld)",
                                  http_code);
        slack_event_upload_ctx_free(ctx);
        return;
    }

    /*
     * Pass files as a real JSON array object — form encoder emits compact
     * JSON. (Stringifying then wrapping in a string double-escaped quotes
     * and broke channel share.)
     */
    files_arr = json_object_new_array();
    file_obj = json_object_new_object();
    params = json_object_new_object();
    if (!files_arr || !file_obj || !params)
    {
        if (files_arr)
            json_object_put(files_arr);
        if (file_obj)
            json_object_put(file_obj);
        if (params)
            json_object_put(params);
        slack_event_upload_printf(ctx, 1, "upload complete: out of memory");
        slack_event_upload_ctx_free(ctx);
        return;
    }
    json_object_object_add(file_obj, "id",
                           json_object_new_string(
                               ctx->file_id ? ctx->file_id : ""));
    json_object_object_add(file_obj, "title",
                           json_object_new_string(
                               ctx->filename ? ctx->filename : "file"));
    json_object_array_add(files_arr, file_obj);
    json_object_object_add(params, "files", files_arr);
    json_object_object_add(params, "channel_id",
                           json_object_new_string(ctx->channel_id));
    /* Some workspaces / legacy paths also honor channels= */
    json_object_object_add(params, "channels",
                           json_object_new_string(ctx->channel_id));
    if (ctx->thread_ts && ctx->thread_ts[0])
    {
        json_object_object_add(params, "thread_ts",
                               json_object_new_string(ctx->thread_ts));
    }

    slack_http_request_new(ctx->workspace, "files.completeUploadExternal",
                           params, slack_event_upload_complete_cb, ctx);
    json_object_put(params);
}

static void
slack_event_upload_url_cb(struct t_weeslack_workspace *workspace,
                           int return_code, const char *output,
                           void *user_data)
{
    struct t_slack_upload_ctx *ctx = user_data;
    struct json_object *json;

    (void) workspace;

    if (!ctx)
        return;

    if (return_code != 0 || !output)
    {
        slack_event_upload_printf(ctx, 1,
                                  "getUploadURL failed (rc=%d)", return_code);
        slack_event_upload_ctx_free(ctx);
        return;
    }

    json = slack_json_decode(output);
    if (!json)
    {
        slack_event_upload_printf(ctx, 1, "getUploadURL: invalid response");
        slack_event_upload_ctx_free(ctx);
        return;
    }

    if (slack_api_check_error(workspace, json, "files.getUploadURLExternal"))
    {
        struct json_object *error_obj;
        const char *err = "unknown";

        if (json_object_object_get_ex(json, "error", &error_obj))
            err = json_object_get_string(error_obj);
        slack_event_upload_printf(ctx, 1, "getUploadURL failed: %s",
                                  err ? err : "unknown");
        json_object_put(json);
        slack_event_upload_ctx_free(ctx);
        return;
    }

    {
        struct json_object *url_obj, *id_obj;
        if (json_object_object_get_ex(json, "upload_url", &url_obj))
            ctx->upload_url = strdup(json_object_get_string(url_obj));
        if (json_object_object_get_ex(json, "file_id", &id_obj))
            ctx->file_id = strdup(json_object_get_string(id_obj));
    }
    json_object_put(json);

    if (!ctx->upload_url || !ctx->file_id)
    {
        slack_event_upload_printf(ctx, 1, "upload URL missing fields");
        slack_event_upload_ctx_free(ctx);
        return;
    }

    /* Binary PUT via libcurl multi (async; no external curl CLI). */
    if (!slack_http_curl_put_file_ws(ctx->workspace, ctx->upload_url,
                                     ctx->file_path, NULL,
                                     slack_event_upload_put_done, ctx, NULL))
    {
        slack_event_upload_printf(ctx, 1, "could not start file PUT");
        slack_event_upload_ctx_free(ctx);
    }
}

void
slack_event_upload_file(struct t_weeslack_workspace *workspace,
                         const char *channel_id,
                         const char *file_path,
                         const char *thread_ts)
{
    struct t_slack_upload_ctx *ctx;
    struct stat st;
    char *expanded = NULL;
    const char *path;
    const char *base;
    struct t_slack_channel *ch;
    struct t_gui_buffer *buf = NULL;

    if (!workspace || !channel_id || !file_path || !file_path[0])
        return;

    ch = slack_channel_search(channel_id);
    if (ch && ch->buffer)
        buf = ch->buffer;
    else if (workspace->server_buffer)
        buf = workspace->server_buffer;

    expanded = slack_event_expand_path(file_path);
    path = expanded ? expanded : file_path;

    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
    {
        weechat_printf(buf, "%sweeslack: cannot read file %s",
                       weechat_prefix("error"), path);
        free(expanded);
        return;
    }

    base = strrchr(path, '/');
    base = base ? base + 1 : path;

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
    {
        free(expanded);
        return;
    }

    ctx->workspace = workspace;
    ctx->channel_id = strdup(channel_id);
    ctx->file_path = expanded ? expanded : strdup(path);
    expanded = NULL; /* owned by ctx or freed */
    ctx->thread_ts = thread_ts ? strdup(thread_ts) : NULL;
    ctx->filename = strdup(base);
    ctx->length = (long)st.st_size;

    if (!ctx->channel_id || !ctx->file_path || !ctx->filename)
    {
        free(expanded);
        slack_event_upload_ctx_free(ctx);
        return;
    }

    slack_event_upload_printf(ctx, 0, "uploading %s (%ld bytes)...",
                              ctx->filename, ctx->length);

    {
        struct json_object *params = json_object_new_object();
        json_object_object_add(params, "filename",
                               json_object_new_string(ctx->filename));
        json_object_object_add(params, "length",
                               json_object_new_int64(ctx->length));
        slack_http_request_new(workspace, "files.getUploadURLExternal", params,
                               slack_event_upload_url_cb, ctx);
        json_object_put(params);
    }
}

static void
slack_event_set_topic_http_cb(struct t_weeslack_workspace *workspace,
                               int return_code, const char *output,
                               void *user_data)
{
    (void) user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: set topic failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (json)
    {
        if (!slack_api_check_error(workspace, json, "conversations.setTopic"))
        {
            SLACK_WS_PRINTF(workspace, "%sweeslack: topic updated",
                            weechat_prefix("network"));
        }
        json_object_put(json);
    }
}

/*
 * Set channel topic via conversations.setTopic.
 */
void
slack_event_set_topic(struct t_weeslack_workspace *workspace,
                       const char *channel_id,
                       const char *topic)
{
    if (!workspace || !channel_id || !topic)
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "topic",
                           json_object_new_string(topic));
    slack_http_request_new(workspace, "conversations.setTopic", params,
                           slack_event_set_topic_http_cb, NULL);
    json_object_put(params);
}

struct t_slack_open_dm_ctx
{
    char *peer_id;     /* single-peer id, or NULL for mpim */
    char *peer_name;   /* buffer display name */
    int is_mpdm;
};

static void
slack_event_open_dm_ctx_free(struct t_slack_open_dm_ctx *ctx)
{
    if (!ctx)
        return;
    free(ctx->peer_id);
    free(ctx->peer_name);
    free(ctx);
}

static void
slack_event_open_dm_http_cb(struct t_weeslack_workspace *workspace,
                             int return_code, const char *output,
                             void *user_data)
{
    struct t_slack_open_dm_ctx *ctx = user_data;
    enum slack_channel_type ctype;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: open DM failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        slack_event_open_dm_ctx_free(ctx);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
    {
        slack_event_open_dm_ctx_free(ctx);
        return;
    }

    if (slack_api_check_error(workspace, json, "conversations.open"))
    {
        json_object_put(json);
        slack_event_open_dm_ctx_free(ctx);
        return;
    }

    ctype = (ctx && ctx->is_mpdm) ? SLACK_CHANNEL_TYPE_MPDM
                                  : SLACK_CHANNEL_TYPE_DM;

    struct json_object *channel_obj;
    if (json_object_object_get_ex(json, "channel", &channel_obj))
    {
        struct json_object *id_obj;
        if (json_object_object_get_ex(channel_obj, "id", &id_obj))
        {
            const char *channel_id = json_object_get_string(id_obj);
            const char *name = (ctx && ctx->peer_name && ctx->peer_name[0])
                ? ctx->peer_name
                : ((ctx && ctx->peer_id) ? ctx->peer_id : channel_id);
            struct t_slack_channel *channel = slack_channel_search(channel_id);

            if (!channel)
            {
                channel = slack_channel_new(channel_id, name, ctype);
                if (channel)
                    slack_channel_set_workspace(channel, workspace);
                if (channel && ctx && ctx->peer_id && !ctx->is_mpdm)
                {
                    free(channel->user_id);
                    channel->user_id = strdup(ctx->peer_id);
                }
                if (channel && workspace)
                    slack_buffer_new(workspace, channel);
            }
            else if (channel->buffer == NULL && workspace)
            {
                slack_buffer_new(workspace, channel);
            }
            if (channel && channel->buffer &&
                weechat_config_boolean(weeslack_config.switch_buffer_on_join))
                weechat_buffer_set(channel->buffer, "display", "1");
        }
    }

    json_object_put(json);
    slack_event_open_dm_ctx_free(ctx);
}

/*
 * Open a 1:1 DM or multi-party IM.
 * user_spec: "alice", "U123", or "alice,bob,@carol" (comma-separated).
 */
void
slack_event_open_dm(struct t_weeslack_workspace *workspace,
                     const char *user_spec)
{
    struct t_slack_open_dm_ctx *ctx;
    char *copy, *save, *tok;
    char users_csv[1024];
    char names_buf[512];
    size_t csv_len = 0, names_len = 0;
    int n_users = 0;
    char *first_id = NULL;

    if (!workspace || !user_spec || !user_spec[0])
        return;

    copy = strdup(user_spec);
    if (!copy)
        return;

    users_csv[0] = '\0';
    names_buf[0] = '\0';

    for (tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save))
    {
        struct t_slack_user *user;
        const char *uid, *disp;
        size_t ulen, dlen;

        while (*tok == ' ' || *tok == '\t' || *tok == '@')
            tok++;
        if (!tok[0])
            continue;

        user = slack_user_search_name_ws(workspace, tok);
        if (!user)
            user = slack_user_search_ws(workspace, tok);
        uid = user ? user->id : tok;
        disp = user ? slack_user_best_name(user) : tok;
        if (!uid || !uid[0])
            continue;

        ulen = strlen(uid);
        if (csv_len + ulen + 2 >= sizeof(users_csv))
            break;
        if (csv_len > 0)
            users_csv[csv_len++] = ',';
        memcpy(users_csv + csv_len, uid, ulen);
        csv_len += ulen;
        users_csv[csv_len] = '\0';

        dlen = strlen(disp);
        if (names_len + dlen + 2 < sizeof(names_buf))
        {
            if (names_len > 0)
                names_buf[names_len++] = ',';
            memcpy(names_buf + names_len, disp, dlen);
            names_len += dlen;
            names_buf[names_len] = '\0';
        }

        if (!first_id)
            first_id = strdup(uid);
        n_users++;
    }
    free(copy);

    if (n_users == 0)
    {
        free(first_id);
        SLACK_WS_PRINTF(workspace, "%sweeslack: no users to open DM with",
                        weechat_prefix("error"));
        return;
    }

    /* Include self in MPDM members (Slack expects it). Token-wise match. */
    if (n_users > 1 && workspace->my_user_id && workspace->my_user_id[0])
    {
        const char *me = workspace->my_user_id;
        int has_self = 0;
        {
            char *tmp = strdup(users_csv);
            if (tmp)
            {
                char *save = NULL, *tok = strtok_r(tmp, ",", &save);
                while (tok)
                {
                    if (strcmp(tok, me) == 0)
                    {
                        has_self = 1;
                        break;
                    }
                    tok = strtok_r(NULL, ",", &save);
                }
                free(tmp);
            }
        }
        if (!has_self)
        {
            size_t mlen = strlen(me);
            if (csv_len + mlen + 2 < sizeof(users_csv))
            {
                users_csv[csv_len++] = ',';
                memcpy(users_csv + csv_len, me, mlen);
                csv_len += mlen;
                users_csv[csv_len] = '\0';
            }
        }
    }

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
    {
        free(first_id);
        return;
    }
    ctx->is_mpdm = (n_users > 1) ? 1 : 0;
    ctx->peer_id = first_id;
    ctx->peer_name = strdup(names_buf[0] ? names_buf
                                         : (first_id ? first_id : "dm"));
    if (!ctx->peer_name)
    {
        slack_event_open_dm_ctx_free(ctx);
        return;
    }

    {
        struct json_object *params = json_object_new_object();
        json_object_object_add(params, "users",
                               json_object_new_string(users_csv));
        slack_http_request_new(workspace, "conversations.open", params,
                               slack_event_open_dm_http_cb, ctx);
        json_object_put(params);
    }
}

static void
slack_event_simple_api_cb(struct t_weeslack_workspace *workspace,
                           int return_code, const char *output,
                           void *user_data)
{
    const char *ctx = user_data ? (const char *)user_data : "API";

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: %s failed (rc=%d)",
                        weechat_prefix("error"), ctx, return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (json)
    {
        if (!slack_api_check_error(workspace, json, ctx))
        {
            SLACK_WS_PRINTF(workspace, "%sweeslack: %s ok",
                            weechat_prefix("network"), ctx);
        }
        json_object_put(json);
    }
}

void
slack_event_set_dnd(struct t_weeslack_workspace *workspace, int enable)
{
    if (!workspace)
        return;

    if (enable)
    {
        struct json_object *params = json_object_new_object();
        /* 24h num_minutes default when enabling */
        json_object_object_add(params, "num_minutes",
                               json_object_new_int(24 * 60));
        slack_http_request_new(workspace, "dnd.setSnooze", params,
                               slack_event_simple_api_cb, (void *)"dnd.setSnooze");
        json_object_put(params);
    }
    else
    {
        slack_http_request_new(workspace, "dnd.endSnooze", NULL,
                               slack_event_simple_api_cb, (void *)"dnd.endSnooze");
    }
}

void
slack_event_set_presence(struct t_weeslack_workspace *workspace,
                          const char *presence)
{
    if (!workspace || !presence || !presence[0])
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "presence",
                           json_object_new_string(presence));
    slack_http_request_new(workspace, "users.setPresence", params,
                           slack_event_simple_api_cb, (void *)"users.setPresence");
    json_object_put(params);
}

void
slack_event_set_profile_status(struct t_weeslack_workspace *workspace,
                                const char *status_emoji,
                                const char *status_text)
{
    struct json_object *params, *profile;
    char emoji_buf[64];
    const char *emoji = status_emoji ? status_emoji : "";
    const char *text = status_text ? status_text : "";

    if (!workspace)
        return;

    /* Accept :name: or name */
    if (emoji[0] == ':' && emoji[1])
    {
        size_t n = strlen(emoji);
        if (n >= 3 && emoji[n - 1] == ':' && n - 2 < sizeof(emoji_buf))
        {
            memcpy(emoji_buf, emoji + 1, n - 2);
            emoji_buf[n - 2] = '\0';
            emoji = emoji_buf;
        }
    }

    profile = json_object_new_object();
    if (!profile)
        return;
    json_object_object_add(profile, "status_emoji",
                           json_object_new_string(emoji));
    json_object_object_add(profile, "status_text",
                           json_object_new_string(text));

    params = json_object_new_object();
    if (!params)
    {
        json_object_put(profile);
        return;
    }
    /* form-encoded as profile={...JSON...} */
    json_object_object_add(params, "profile", profile);
    slack_http_request_new(workspace, "users.profile.set", params,
                           slack_event_simple_api_cb,
                           (void *)"users.profile.set");
    json_object_put(params);
}

static void
slack_event_create_channel_cb(struct t_weeslack_workspace *workspace,
                               int return_code, const char *output,
                               void *user_data)
{
    char *name_hint = user_data;
    struct json_object *json, *ch_obj, *id_obj, *name_obj;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: create channel failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        free(name_hint);
        return;
    }

    json = slack_json_decode(output);
    if (!json)
    {
        free(name_hint);
        return;
    }

    if (slack_api_check_error(workspace, json, "conversations.create"))
    {
        json_object_put(json);
        free(name_hint);
        return;
    }

    if (json_object_object_get_ex(json, "channel", &ch_obj))
    {
        const char *cid = NULL, *cname = NULL;
        enum slack_channel_type ctype = SLACK_CHANNEL_TYPE_CHANNEL;
        struct t_slack_channel *ch;
        struct json_object *is_priv;

        if (json_object_object_get_ex(ch_obj, "id", &id_obj))
            cid = json_object_get_string(id_obj);
        if (json_object_object_get_ex(ch_obj, "name", &name_obj))
            cname = json_object_get_string(name_obj);
        if (json_object_object_get_ex(ch_obj, "is_private", &is_priv) &&
            json_object_get_boolean(is_priv))
            ctype = SLACK_CHANNEL_TYPE_GROUP;

        if (cid)
        {
            ch = slack_channel_search(cid);
            if (!ch)
                ch = slack_channel_new(cid,
                                       cname && cname[0] ? cname : cid,
                                       ctype);
            if (ch)
            {
                slack_channel_set_workspace(ch, workspace);
                slack_channel_update(ch, ch_obj);
                ch->is_member = 1;
                if (!ch->buffer)
                    slack_buffer_new(workspace, ch);
                if (ch->buffer &&
                    weechat_config_boolean(weeslack_config.switch_buffer_on_join))
                    weechat_buffer_set(ch->buffer, "display", "1");
                SLACK_WS_PRINTF(workspace, "%sweeslack: created #%s",
                                weechat_prefix("network"),
                                ch->name ? ch->name : cid);
            }
        }
    }
    else
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: created channel %s",
                        weechat_prefix("network"),
                        name_hint ? name_hint : "");
    }

    json_object_put(json);
    free(name_hint);
}

void
slack_event_create_channel(struct t_weeslack_workspace *workspace,
                            const char *name, int is_private)
{
    struct json_object *params;
    const char *arg;
    char *hint;

    if (!workspace || !name || !name[0])
        return;

    arg = name;
    if (arg[0] == '#')
        arg++;

    hint = strdup(arg);
    params = json_object_new_object();
    json_object_object_add(params, "name", json_object_new_string(arg));
    json_object_object_add(params, "is_private",
                           json_object_new_boolean(is_private ? 1 : 0));
    slack_http_request_new(workspace, "conversations.create", params,
                           slack_event_create_channel_cb, hint);
    json_object_put(params);
}

void
slack_event_invite_user(struct t_weeslack_workspace *workspace,
                         const char *channel_id,
                         const char *user_id_or_name)
{
    struct json_object *params;
    struct t_slack_user *user;
    const char *uid;

    if (!workspace || !channel_id || !channel_id[0] ||
        !user_id_or_name || !user_id_or_name[0])
        return;

    uid = user_id_or_name;
    if (uid[0] == '@')
        uid++;

    /* Resolve nick → user id when not already a U… id */
    if (!(uid[0] == 'U' || uid[0] == 'W'))
    {
        user = slack_user_search_name_ws(workspace, uid);
        if (!user)
        {
            SLACK_WS_PRINTF(workspace, "%sweeslack: user not found: %s",
                            weechat_prefix("error"), user_id_or_name);
            return;
        }
        uid = user->id;
    }

    params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "users",
                           json_object_new_string(uid));
    slack_http_request_new(workspace, "conversations.invite", params,
                           slack_event_simple_api_cb,
                           (void *)"conversations.invite");
    json_object_put(params);
}

void
slack_event_send_me_message(struct t_weeslack_workspace *workspace,
                             const char *channel_id,
                             const char *text,
                             const char *thread_ts)
{
    struct json_object *params;

    if (!workspace || !channel_id || !text || !text[0])
        return;

    params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "text",
                           json_object_new_string(text));
    /* Prefer authed user authorship over app bot (classic token apps). */
    json_object_object_add(params, "as_user", json_object_new_boolean(1));
    if (thread_ts && thread_ts[0])
    {
        json_object_object_add(params, "thread_ts",
                               json_object_new_string(thread_ts));
    }
    slack_http_request_new(workspace, "chat.meMessage", params,
                           slack_event_send_message_cb, NULL);
    json_object_put(params);
}

void
slack_event_update_message(struct t_weeslack_workspace *workspace,
                            const char *channel_id,
                            const char *timestamp,
                            const char *text)
{
    struct json_object *params;

    if (!workspace || !channel_id || !timestamp || !text)
        return;

    params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "ts",
                           json_object_new_string(timestamp));
    json_object_object_add(params, "text",
                           json_object_new_string(text));
    slack_http_request_new(workspace, "chat.update", params,
                           slack_event_simple_api_cb, (void *)"chat.update");
    json_object_put(params);
}

void
slack_event_delete_message(struct t_weeslack_workspace *workspace,
                            const char *channel_id,
                            const char *timestamp)
{
    struct json_object *params;

    if (!workspace || !channel_id || !timestamp)
        return;

    params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "ts",
                           json_object_new_string(timestamp));
    slack_http_request_new(workspace, "chat.delete", params,
                           slack_event_simple_api_cb, (void *)"chat.delete");
    json_object_put(params);
}

void
slack_event_slash_command(struct t_weeslack_workspace *workspace,
                           const char *channel_id,
                           const char *command,
                           const char *text)
{
    struct json_object *params;
    char cmd_buf[128];
    const char *cmd;

    if (!workspace || !channel_id || !command || !command[0])
        return;

    if (command[0] == '/')
        cmd = command;
    else
    {
        snprintf(cmd_buf, sizeof(cmd_buf), "/%s", command);
        cmd = cmd_buf;
    }

    params = json_object_new_object();
    if (!params)
        return;
    json_object_object_add(params, "command", json_object_new_string(cmd));
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "text",
                           json_object_new_string(text ? text : ""));
    slack_http_request_new(workspace, "chat.command", params,
                           slack_event_simple_api_cb, (void *)"chat.command");
    json_object_put(params);
}

struct t_slack_mute_ctx
{
    char *channel_id;
    int mute;
};

static void
slack_event_mute_prefs_set_cb(struct t_weeslack_workspace *workspace,
                               int return_code, const char *output,
                               void *user_data)
{
    struct t_slack_mute_ctx *ctx = user_data;
    (void) return_code;

    if (output)
    {
        struct json_object *json = slack_json_decode(output);
        if (json)
        {
            slack_api_check_error(workspace, json, "users.prefs.set mute");
            json_object_put(json);
        }
    }

    if (ctx)
    {
        free(ctx->channel_id);
        free(ctx);
    }
}

static void
slack_event_mute_prefs_get_cb(struct t_weeslack_workspace *workspace,
                               int return_code, const char *output,
                               void *user_data)
{
    struct t_slack_mute_ctx *ctx = user_data;
    char muted[4096];
    char new_muted[4096];
    size_t pos = 0;
    int found = 0;

    muted[0] = '\0';
    new_muted[0] = '\0';

    if (!ctx)
        return;

    if (return_code == 0 && output)
    {
        struct json_object *json = slack_json_decode(output);
        if (json && !slack_api_check_error(workspace, json, "users.prefs.get"))
        {
            struct json_object *prefs, *mc;
            if (json_object_object_get_ex(json, "prefs", &prefs) &&
                json_object_object_get_ex(prefs, "muted_channels", &mc))
            {
                const char *s = json_object_get_string(mc);
                if (s)
                    snprintf(muted, sizeof(muted), "%s", s);
            }
        }
        if (json)
            json_object_put(json);
    }

    /* rebuild muted_channels list */
    if (muted[0])
    {
        char *copy = strdup(muted);
        char *save = NULL;
        char *tok;

        if (copy)
        {
            for (tok = strtok_r(copy, ",", &save); tok;
                 tok = strtok_r(NULL, ",", &save))
            {
                while (*tok == ' ')
                    tok++;
                if (!*tok)
                    continue;
                if (strcmp(tok, ctx->channel_id) == 0)
                {
                    found = 1;
                    if (ctx->mute)
                    {
                        /* keep */
                        if (pos > 0 && pos < sizeof(new_muted) - 1)
                            new_muted[pos++] = ',';
                        snprintf(new_muted + pos, sizeof(new_muted) - pos, "%s",
                                 tok);
                        pos = strlen(new_muted);
                    }
                    /* if unmuting, skip */
                }
                else
                {
                    if (pos > 0 && pos < sizeof(new_muted) - 1)
                        new_muted[pos++] = ',';
                    snprintf(new_muted + pos, sizeof(new_muted) - pos, "%s", tok);
                    pos = strlen(new_muted);
                }
            }
            free(copy);
        }
    }

    if (ctx->mute && !found && ctx->channel_id && ctx->channel_id[0])
    {
        size_t rem = sizeof(new_muted) - pos;

        if (pos > 0 && rem > 1)
        {
            new_muted[pos++] = ',';
            new_muted[pos] = '\0';
            rem = sizeof(new_muted) - pos;
        }
        if (rem > 1)
            snprintf(new_muted + pos, rem, "%s", ctx->channel_id);
    }

    {
        struct json_object *params = json_object_new_object();
        json_object_object_add(params, "muted_channels",
                               json_object_new_string(new_muted));
        slack_http_request_new(workspace, "users.prefs.set", params,
                               slack_event_mute_prefs_set_cb, ctx);
        json_object_put(params);
    }
}

/*
 * Subscribe to presence for Here/Away nicklist (RTM presence_sub).
 * Cap at 750 ids like wee-slack (API JSON size limit).
 */
static void
slack_event_presence_subscribe(struct t_weeslack_workspace *workspace)
{
    struct json_object *msg, *ids;
    struct t_slack_user *u;
    int n = 0;
    const int max_ids = 750;

    if (!workspace || !workspace->ws || !workspace->ws->connected ||
        !workspace->ws->handshake_done)
        return;

    msg = json_object_new_object();
    ids = json_object_new_array();
    if (!msg || !ids)
    {
        if (msg)
            json_object_put(msg);
        if (ids)
            json_object_put(ids);
        return;
    }

    json_object_object_add(msg, "type", json_object_new_string("presence_sub"));

    for (u = slack_user_list_global(); u && n < max_ids; u = u->next)
    {
        if (!u->id || !u->id[0])
            continue;
        if (u->workspace && u->workspace != workspace)
            continue;
        if (slack_user_hide_from_nicklist(u))
            continue;
        json_object_array_add(ids, json_object_new_string(u->id));
        n++;
    }

    /* Always include self */
    if (workspace->my_user_id && workspace->my_user_id[0])
    {
        int has_self = 0;
        int i;
        for (i = 0; i < n; i++)
        {
            struct json_object *e = json_object_array_get_idx(ids, i);
            const char *id = json_object_get_string(e);
            if (id && strcmp(id, workspace->my_user_id) == 0)
            {
                has_self = 1;
                break;
            }
        }
        if (!has_self)
            json_object_array_add(ids,
                                  json_object_new_string(workspace->my_user_id));
    }

    json_object_object_add(msg, "ids", ids);

    if (n > 0 || (workspace->my_user_id && workspace->my_user_id[0]))
    {
        if (slack_ws_send(workspace->ws, msg) == 0)
        {
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: subscribed presence for %d user%s",
                            weechat_prefix("network"), n,
                            n == 1 ? "" : "s");
        }
    }

    json_object_put(msg);
}

/* Apply muted_channels from users.prefs.get after connect (no set). */
static void
slack_event_connect_prefs_cb(struct t_weeslack_workspace *workspace,
                             int return_code, const char *output,
                             void *user_data)
{
    struct json_object *json, *prefs, *mc, *hw;
    const char *s;
    int muted_n = 0;

    (void) user_data;

    if (return_code != 0 || !output)
        return;

    json = slack_json_decode(output);
    if (!json)
        return;
    if (slack_api_check_error(workspace, json, "users.prefs.get"))
    {
        json_object_put(json);
        return;
    }

    if (json_object_object_get_ex(json, "prefs", &prefs))
    {
        if (json_object_object_get_ex(prefs, "muted_channels", &mc))
        {
            s = json_object_get_string(mc);
            if (s && s[0])
            {
                char *copy = strdup(s);
                char *tok, *save = NULL;

                if (copy)
                {
                    for (tok = strtok_r(copy, ",", &save); tok;
                         tok = strtok_r(NULL, ",", &save))
                    {
                        struct t_slack_channel *ch;
                        struct t_slack_buffer *sbuf;

                        while (*tok == ' ')
                            tok++;
                        if (!tok[0])
                            continue;
                        ch = slack_channel_search(tok);
                        if (!ch)
                            continue;
                        ch->is_muted = 1;
                        sbuf = slack_buffer_search_by_channel(ch->id);
                        if (sbuf)
                            slack_buffer_set_muted(sbuf, 1);
                        muted_n++;
                    }
                    free(copy);
                }
            }
        }

        if (json_object_object_get_ex(prefs, "highlight_words", &hw))
        {
            s = json_object_get_string(hw);
            free(workspace->highlight_words);
            workspace->highlight_words = (s && s[0]) ? strdup(s) : NULL;
        }
    }

    slack_event_apply_highlight_words(workspace);

    if (muted_n > 0)
    {
        SLACK_WS_PRINTF(workspace,
                        "%sweeslack: applied mute to %d channel%s from prefs",
                        weechat_prefix("network"), muted_n,
                        muted_n == 1 ? "" : "s");
    }

    json_object_put(json);

    /* Presence sub needs users loaded; re-send after full directory is up. */
    if (workspace->connected)
        slack_event_presence_subscribe(workspace);
}

void
slack_event_load_mute_prefs(struct t_weeslack_workspace *workspace)
{
    if (!workspace)
        return;
    slack_http_request_new(workspace, "users.prefs.get", NULL,
                           slack_event_connect_prefs_cb, NULL);
}

/*
 * Mute/unmute: local notify/hotlist + users.prefs muted_channels when possible.
 */
void
slack_event_set_mute(struct t_weeslack_workspace *workspace,
                      const char *channel_id, int mute)
{
    struct t_slack_channel *channel;
    struct t_slack_buffer *sbuf;
    struct t_slack_mute_ctx *ctx;

    if (!workspace || !channel_id || !channel_id[0])
        return;

    channel = slack_channel_search(channel_id);
    sbuf = slack_buffer_search_by_channel(channel_id);
    if (sbuf)
        slack_buffer_set_muted(sbuf, mute);
    else if (channel)
        channel->is_muted = mute ? 1 : 0;

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return;
    ctx->channel_id = strdup(channel_id);
    ctx->mute = mute ? 1 : 0;
    if (!ctx->channel_id)
    {
        free(ctx);
        return;
    }

    slack_http_request_new(workspace, "users.prefs.get", NULL,
                           slack_event_mute_prefs_get_cb, ctx);
}

static void
slack_event_permalink_cb(struct t_weeslack_workspace *workspace,
                          int return_code, const char *output,
                          void *user_data)
{
    struct t_gui_buffer *buffer = user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: permalink failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
        return;

    if (!slack_api_check_error(workspace, json, "chat.getPermalink"))
    {
        struct json_object *permalink_obj;
        if (json_object_object_get_ex(json, "permalink", &permalink_obj))
        {
            const char *permalink = json_object_get_string(permalink_obj);
            if (permalink)
                weechat_printf(buffer, "%s%s",
                                weechat_prefix("network"), permalink);
        }
    }
    json_object_put(json);
}

void
slack_event_get_permalink(struct t_weeslack_workspace *workspace,
                           const char *channel_id,
                           const char *timestamp,
                           struct t_gui_buffer *buffer)
{
    if (!workspace || !channel_id || !timestamp)
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "message_ts",
                           json_object_new_string(timestamp));
    slack_http_request_new(workspace, "chat.getPermalink", params,
                           slack_event_permalink_cb, buffer);
    json_object_put(params);
}

void
slack_event_pin_message(struct t_weeslack_workspace *workspace,
                         const char *channel_id,
                         const char *timestamp,
                         int pin)
{
    if (!workspace || !channel_id || !timestamp)
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "timestamp",
                           json_object_new_string(timestamp));
    slack_http_request_new(workspace,
                           pin ? "pins.add" : "pins.remove",
                           params,
                           slack_event_simple_api_cb,
                           (void *)(pin ? "pins.add" : "pins.remove"));
    json_object_put(params);
}

static void
slack_event_search_http_cb(struct t_weeslack_workspace *workspace,
                            int return_code, const char *output,
                            void *user_data)
{
    struct t_gui_buffer *buffer = user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: search failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
        return;

    if (slack_api_check_error(workspace, json, "search.messages"))
    {
        json_object_put(json);
        return;
    }

    struct json_object *messages_obj;
    if (json_object_object_get_ex(json, "messages", &messages_obj))
    {
        struct json_object *total_obj;
        int total = 0;
        if (json_object_object_get_ex(messages_obj, "total", &total_obj))
            total = json_object_get_int(total_obj);

        weechat_printf(buffer, "%sweeslack: %d results found",
                        weechat_prefix("network"), total);

        struct json_object *matches_obj;
        if (json_object_object_get_ex(messages_obj, "matches", &matches_obj))
        {
            int count = json_object_array_length(matches_obj);
            for (int i = 0; i < count && i < 20; i++)
            {
                struct json_object *match = json_object_array_get_idx(matches_obj, i);
                struct json_object *text_obj, *ts_obj, *ch_obj, *name_obj;
                struct json_object *user_obj, *username_obj;
                const char *text = "?", *ts = "?", *ch = "?", *who = "";
                char ch_disp[128];
                char *fmt = NULL, *emoji = NULL, *ment = NULL;
                struct t_slack_channel *sch = NULL;
                struct t_slack_user *su = NULL;

                if (json_object_object_get_ex(match, "text", &text_obj))
                    text = json_object_get_string(text_obj);
                if (json_object_object_get_ex(match, "ts", &ts_obj))
                    ts = json_object_get_string(ts_obj);
                if (json_object_object_get_ex(match, "username", &username_obj))
                    who = json_object_get_string(username_obj);
                if (json_object_object_get_ex(match, "user", &user_obj))
                {
                    const char *uid = json_object_get_string(user_obj);
                    su = uid ? slack_user_search(uid) : NULL;
                    if (su)
                        who = slack_user_best_name(su);
                    else if (!who[0] && uid)
                        who = uid;
                }
                if (json_object_object_get_ex(match, "channel", &ch_obj))
                {
                    if (json_object_is_type(ch_obj, json_type_object) &&
                        json_object_object_get_ex(ch_obj, "name", &name_obj))
                        ch = json_object_get_string(name_obj);
                    else if (json_object_is_type(ch_obj, json_type_string))
                    {
                        ch = json_object_get_string(ch_obj);
                        sch = slack_channel_search(ch);
                        if (sch && sch->name && sch->name[0])
                            ch = sch->name;
                    }
                    else if (json_object_is_type(ch_obj, json_type_object))
                    {
                        struct json_object *id_obj;
                        if (json_object_object_get_ex(ch_obj, "id", &id_obj))
                        {
                            const char *cid = json_object_get_string(id_obj);
                            sch = cid ? slack_channel_search(cid) : NULL;
                            if (sch && sch->name)
                                ch = sch->name;
                        }
                    }
                }

                snprintf(ch_disp, sizeof(ch_disp), "%s%s",
                         (sch && (sch->type == SLACK_CHANNEL_TYPE_DM ||
                                  sch->type == SLACK_CHANNEL_TYPE_MPDM))
                             ? "" : "#",
                         ch ? ch : "?");

                fmt = slack_event_render_formatting(text);
                emoji = slack_event_apply_emoji_mode(workspace, fmt ? fmt : text);
                ment = slack_event_format_mentions(workspace,
                                                   emoji ? emoji : text, sch);

                weechat_printf(buffer, "%s  [%s] %s%s%s: %.120s%s",
                                weechat_prefix("network"),
                                ch_disp,
                                who && who[0] ? who : "",
                                who && who[0] ? " " : "",
                                ts ? ts : "?",
                                ment ? ment : text,
                                (ment && strlen(ment) > 120) ||
                                (!ment && strlen(text) > 120) ? "..." : "");
                free(fmt);
                free(emoji);
                free(ment);
            }
        }
    }

    json_object_put(json);
}

void
slack_event_search_messages(struct t_weeslack_workspace *workspace,
                             const char *query,
                             struct t_gui_buffer *buffer)
{
    if (!workspace || !query || !query[0])
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "query", json_object_new_string(query));
    json_object_object_add(params, "count", json_object_new_int(15));
    slack_http_request_new(workspace, "search.messages", params,
                           slack_event_search_http_cb, buffer);
    json_object_put(params);
}

void
slack_event_react(struct t_weeslack_workspace *workspace,
                   const char *channel_id, const char *timestamp,
                   const char *emoji, int add)
{
    char name[64];
    const char *e;

    if (!workspace || !channel_id || !timestamp || !emoji || !emoji[0])
        return;

    e = emoji;
    if (e[0] == ':')
    {
        size_t n = strlen(e);
        if (n >= 2 && e[n - 1] == ':')
        {
            if (n - 2 == 0 || n - 2 >= sizeof(name))
                return;
            memcpy(name, e + 1, n - 2);
            name[n - 2] = '\0';
            e = name;
        }
        else
        {
            return;
        }
    }
    if (!e[0])
        return;
    /* Slack emoji names: lowercase alnum plus _ + - . */
    for (const char *c = e; *c; c++)
    {
        unsigned char ch = (unsigned char)*c;
        if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') ||
              ch == '_' || ch == '+' || ch == '-' || ch == '.'))
            return;
    }

    {
        struct json_object *params = json_object_new_object();
        json_object_object_add(params, "channel",
                               json_object_new_string(channel_id));
        json_object_object_add(params, "timestamp",
                               json_object_new_string(timestamp));
        json_object_object_add(params, "name",
                               json_object_new_string(e));
        slack_http_request_new(workspace,
                               add ? "reactions.add" : "reactions.remove",
                               params,
                               slack_event_simple_api_cb,
                               (void *)(add ? "reactions.add" : "reactions.remove"));
        json_object_put(params);
    }
}

void
slack_event_set_subscribe(struct t_weeslack_workspace *workspace,
                           struct t_slack_channel *channel,
                           int subscribe)
{
    struct t_slack_buffer *sbuf;
    const char *parent_id = NULL;
    const char *thread_ts = NULL;
    char parent_buf[128];
    char ts_buf[64];

    if (!channel)
        return;

    channel->is_subscribed = subscribe ? 1 : 0;

    /* Resolve parent channel + thread_ts for API */
    if (channel->type == SLACK_CHANNEL_TYPE_THREAD && channel->id)
    {
        const char *prefix = "thread_";
        if (strncmp(channel->id, prefix, 7) == 0)
        {
            const char *rest = channel->id + 7;
            const char *us = strchr(rest, '_');
            if (us && (size_t)(us - rest) < sizeof(parent_buf))
            {
                memcpy(parent_buf, rest, (size_t)(us - rest));
                parent_buf[us - rest] = '\0';
                parent_id = parent_buf;
                thread_ts = us + 1;
            }
        }
    }

    if (workspace && parent_id && thread_ts && thread_ts[0])
    {
        struct json_object *params = json_object_new_object();
        const char *last_read = thread_ts;

        if (channel->last_message_ts && channel->last_message_ts[0])
            last_read = channel->last_message_ts;
        snprintf(ts_buf, sizeof(ts_buf), "%s", last_read);

        json_object_object_add(params, "channel",
                               json_object_new_string(parent_id));
        json_object_object_add(params, "thread_ts",
                               json_object_new_string(thread_ts));
        json_object_object_add(params, "last_read",
                               json_object_new_string(ts_buf));
        slack_http_request_new(
            workspace,
            subscribe ? "subscriptions.thread.add"
                      : "subscriptions.thread.remove",
            params,
            slack_event_simple_api_cb,
            (void *)(subscribe ? "subscriptions.thread.add"
                               : "subscriptions.thread.remove"));
        json_object_put(params);
    }

    if (channel->buffer)
    {
        weechat_buffer_set(channel->buffer, "localvar_set_slack_subscribed",
                           subscribe ? "1" : "0");
        if (channel->type == SLACK_CHANNEL_TYPE_THREAD)
            weechat_buffer_set(channel->buffer, "notify",
                               subscribe ? "message" : "none");
    }

    sbuf = slack_buffer_search_by_channel(channel->id);
    if (sbuf && sbuf->buffer && channel->type == SLACK_CHANNEL_TYPE_THREAD)
        weechat_buffer_set(sbuf->buffer, "notify",
                           subscribe ? "message" : "none");
}

/* ============================================================
 * File download (authenticated libcurl multi)
 * ============================================================ */

struct t_slack_dl_ctx
{
    struct t_weeslack_workspace *workspace;
    char *path;
    struct t_gui_buffer *buffer;
    char *mimetype;
    int quiet; /* auto-download: less chat noise */
    /* 1 = already previewed (e.g. local path after /upload); still save file */
    int skip_icat;
    /* Non-NULL: history prep download — count down, no icat until phase 2. */
    struct t_slack_hist_gate *hist_gate;
};

/* ---- Kitty /icat previews (weechat-icat), Xepher-style ---- */

/*
 * Own uploads call /icat on the local path. When the RTM share arrives we still
 * auto-download into the Xepher tree, but skip a second /icat for these ids.
 */
#define SLACK_RECENT_SELF_UPLOAD_MAX 16
#define SLACK_RECENT_SELF_UPLOAD_SEC 120

static struct
{
    char id[48];
    time_t when;
} g_recent_self_uploads[SLACK_RECENT_SELF_UPLOAD_MAX];

static void
slack_event_remember_self_upload(const char *file_id)
{
    int i, oldest;
    time_t now, oldest_t;

    if (!file_id || !file_id[0])
        return;
    now = time(NULL);
    oldest = 0;
    oldest_t = g_recent_self_uploads[0].when;
    for (i = 0; i < SLACK_RECENT_SELF_UPLOAD_MAX; i++)
    {
        if (g_recent_self_uploads[i].id[0] &&
            strcmp(g_recent_self_uploads[i].id, file_id) == 0)
        {
            g_recent_self_uploads[i].when = now;
            return;
        }
        if (g_recent_self_uploads[i].when < oldest_t)
        {
            oldest_t = g_recent_self_uploads[i].when;
            oldest = i;
        }
    }
    snprintf(g_recent_self_uploads[oldest].id,
             sizeof(g_recent_self_uploads[oldest].id), "%s", file_id);
    g_recent_self_uploads[oldest].when = now;
}

static int
slack_event_is_recent_self_upload(const char *file_id)
{
    int i;
    time_t now;

    if (!file_id || !file_id[0])
        return 0;
    now = time(NULL);
    for (i = 0; i < SLACK_RECENT_SELF_UPLOAD_MAX; i++)
    {
        if (g_recent_self_uploads[i].id[0] &&
            strcmp(g_recent_self_uploads[i].id, file_id) == 0 &&
            now - g_recent_self_uploads[i].when <= SLACK_RECENT_SELF_UPLOAD_SEC)
            return 1;
    }
    return 0;
}

static int
slack_event_icat_command_registered(void)
{
    struct t_infolist *il;
    int found;

    /* "command,icat" → hooks named icat of type command */
    il = weechat_infolist_get("hook", NULL, "command,icat");
    if (!il)
        return 0;
    found = (weechat_infolist_next(il) != 0);
    weechat_infolist_free(il);
    return found;
}

/*
 * True only when /icat exists. Caches a positive result; keeps re-probing
 * until success so a mid-session /script load icat.py is picked up.
 * Warns once if enabled but missing — never runs /icat when absent
 * (would print "unknown command" into the buffer).
 */
static int
slack_event_icat_available(struct t_gui_buffer *warn_buf)
{
    static int confirmed;
    static int warned;

    if (confirmed)
        return 1;
    if (!slack_event_icat_command_registered())
    {
        if (!warned &&
            weechat_config_boolean(weeslack_config.icat_enabled))
        {
            warned = 1;
            weechat_printf(
                warn_buf,
                "%sweeslack: look.icat_enabled is on but /icat is not "
                "available — load weechat-icat (e.g. /script load icat.py)",
                weechat_prefix("error"));
        }
        return 0;
    }
    confirmed = 1;
    return 1;
}

static int
slack_event_is_image_mime(const char *mime)
{
    return (mime && strncmp(mime, "image/", 6) == 0);
}

static int
slack_event_is_image_filetype(const char *ft)
{
    if (!ft || !ft[0])
        return 0;
    return (weechat_strcasecmp(ft, "png") == 0 ||
            weechat_strcasecmp(ft, "jpg") == 0 ||
            weechat_strcasecmp(ft, "jpeg") == 0 ||
            weechat_strcasecmp(ft, "gif") == 0 ||
            weechat_strcasecmp(ft, "webp") == 0 ||
            weechat_strcasecmp(ft, "bmp") == 0 ||
            weechat_strcasecmp(ft, "heic") == 0 ||
            weechat_strcasecmp(ft, "heif") == 0);
}

static int
slack_event_is_image_path(const char *path)
{
    const char *dot = NULL;
    const char *p;
    char ext[16];
    size_t n;

    if (!path || !path[0])
        return 0;
    for (p = path; *p && *p != '?'; p++)
    {
        if (*p == '.')
            dot = p;
    }
    if (!dot || !dot[1])
        return 0;
    n = 0;
    for (p = dot; *p && *p != '?' && n + 1 < sizeof(ext); p++)
        ext[n++] = (char)((*p >= 'A' && *p <= 'Z') ? *p + 32 : *p);
    ext[n] = '\0';
    return (strcmp(ext, ".jpg") == 0 || strcmp(ext, ".jpeg") == 0 ||
            strcmp(ext, ".png") == 0 || strcmp(ext, ".gif") == 0 ||
            strcmp(ext, ".webp") == 0 || strcmp(ext, ".bmp") == 0 ||
            strcmp(ext, ".heic") == 0 || strcmp(ext, ".heif") == 0);
}

static int
slack_event_is_video_mime(const char *mime)
{
    return (mime && strncmp(mime, "video/", 6) == 0);
}

static int
slack_event_is_video_filetype(const char *ft)
{
    if (!ft || !ft[0])
        return 0;
    return (weechat_strcasecmp(ft, "mp4") == 0 ||
            weechat_strcasecmp(ft, "m4v") == 0 ||
            weechat_strcasecmp(ft, "mov") == 0 ||
            weechat_strcasecmp(ft, "webm") == 0 ||
            weechat_strcasecmp(ft, "mkv") == 0 ||
            weechat_strcasecmp(ft, "avi") == 0 ||
            weechat_strcasecmp(ft, "wmv") == 0 ||
            weechat_strcasecmp(ft, "flv") == 0 ||
            weechat_strcasecmp(ft, "mpeg") == 0 ||
            weechat_strcasecmp(ft, "mpg") == 0 ||
            weechat_strcasecmp(ft, "3gp") == 0 ||
            weechat_strcasecmp(ft, "ogv") == 0);
}

static int
slack_event_is_video_path(const char *path)
{
    const char *dot = NULL;
    const char *p;
    char ext[16];
    size_t n;

    if (!path || !path[0])
        return 0;
    for (p = path; *p && *p != '?'; p++)
    {
        if (*p == '.')
            dot = p;
    }
    if (!dot || !dot[1])
        return 0;
    n = 0;
    for (p = dot; *p && *p != '?' && n + 1 < sizeof(ext); p++)
        ext[n++] = (char)((*p >= 'A' && *p <= 'Z') ? *p + 32 : *p);
    ext[n] = '\0';
    return (strcmp(ext, ".mp4") == 0 || strcmp(ext, ".m4v") == 0 ||
            strcmp(ext, ".mov") == 0 || strcmp(ext, ".webm") == 0 ||
            strcmp(ext, ".mkv") == 0 || strcmp(ext, ".avi") == 0 ||
            strcmp(ext, ".wmv") == 0 || strcmp(ext, ".flv") == 0 ||
            strcmp(ext, ".mpeg") == 0 || strcmp(ext, ".mpg") == 0 ||
            strcmp(ext, ".3gp") == 0 || strcmp(ext, ".ogv") == 0);
}

static int
slack_event_is_video(const char *path, const char *mimetype)
{
    return slack_event_is_video_mime(mimetype) ||
           slack_event_is_video_path(path);
}

/* PNG / JPEG pixel size for /icat -columns/-rows (Xepher util). */
static void
slack_event_read_image_dimensions(const char *path,
                                   unsigned int *out_w, unsigned int *out_h)
{
    FILE *fp;
    unsigned char hdr[24];
    size_t n;

    *out_w = 0;
    *out_h = 0;
    if (!path)
        return;
    fp = fopen(path, "rb");
    if (!fp)
        return;
    n = fread(hdr, 1, sizeof(hdr), fp);
    if (n >= 24 &&
        hdr[0] == 0x89 && hdr[1] == 'P' && hdr[2] == 'N' && hdr[3] == 'G')
    {
        *out_w = ((unsigned int)hdr[16] << 24) | ((unsigned int)hdr[17] << 16) |
                 ((unsigned int)hdr[18] << 8) | (unsigned int)hdr[19];
        *out_h = ((unsigned int)hdr[20] << 24) | ((unsigned int)hdr[21] << 16) |
                 ((unsigned int)hdr[22] << 8) | (unsigned int)hdr[23];
        fclose(fp);
        return;
    }
    if (n >= 3 && hdr[0] == 0xFF && hdr[1] == 0xD8 && hdr[2] == 0xFF)
    {
        unsigned char buf[65536];
        size_t total;
        size_t i;

        fseek(fp, 2, SEEK_SET);
        total = fread(buf, 1, sizeof(buf), fp);
        for (i = 0; i + 8 < total; i++)
        {
            if (buf[i] == 0xFF &&
                (buf[i + 1] == 0xC0 || buf[i + 1] == 0xC1 ||
                 buf[i + 1] == 0xC2))
            {
                *out_h = ((unsigned int)buf[i + 5] << 8) |
                         (unsigned int)buf[i + 6];
                *out_w = ((unsigned int)buf[i + 7] << 8) |
                         (unsigned int)buf[i + 8];
                break;
            }
        }
    }
    fclose(fp);
}

/*
 * /icat is a Python script. Calling weechat_command("/icat") while already
 * inside /cslack, a Python timer, or nested script API reenters CPython and
 * has SEGV'd (strdup on garbage). Queue previews and run one per timer tick
 * after the current call stack unwinds. Live auto-download still works; it
 * just paints on the next tick instead of mid-handler.
 */
struct t_slack_icat_job
{
    struct t_gui_buffer *buffer;
    char *cmd;
    struct t_slack_icat_job *next;
};

static struct t_slack_icat_job *g_icat_head = NULL;
static struct t_slack_icat_job *g_icat_tail = NULL;
static struct t_hook *g_icat_timer = NULL;

static void
slack_event_icat_job_free(struct t_slack_icat_job *j)
{
    if (!j)
        return;
    free(j->cmd);
    free(j);
}

void
slack_event_icat_queue_clear(void)
{
    struct t_slack_icat_job *j, *n;

    if (g_icat_timer)
    {
        weechat_unhook(g_icat_timer);
        g_icat_timer = NULL;
    }
    for (j = g_icat_head; j; j = n)
    {
        n = j->next;
        slack_event_icat_job_free(j);
    }
    g_icat_head = g_icat_tail = NULL;
}

static int
slack_event_icat_timer_cb(const void *pointer, void *data, int remaining_calls)
{
    struct t_slack_icat_job *j;
    struct t_gui_buffer *buf;

    (void)pointer;
    (void)data;
    (void)remaining_calls;

    j = g_icat_head;
    if (!j)
    {
        if (g_icat_timer)
        {
            weechat_unhook(g_icat_timer);
            g_icat_timer = NULL;
        }
        return WEECHAT_RC_OK;
    }

    g_icat_head = j->next;
    if (!g_icat_head)
        g_icat_tail = NULL;

    /*
     * Only run if the buffer is still ours. Drop the job if the user closed
     * it or the plugin is unloading.
     */
    buf = j->buffer;
    if (buf && !weeslack_plugin_unloading && slack_buffer_search(buf) &&
        j->cmd && j->cmd[0])
        weechat_command(buf, j->cmd);

    slack_event_icat_job_free(j);

    if (!g_icat_head && g_icat_timer)
    {
        weechat_unhook(g_icat_timer);
        g_icat_timer = NULL;
    }
    return WEECHAT_RC_OK;
}

static void
slack_event_icat_queue_ensure_timer(void)
{
    if (g_icat_timer || !g_icat_head)
        return;
    /* One preview per 50ms — keeps Kitty/Python happy under history dumps. */
    g_icat_timer = weechat_hook_timer(50, 0, 0, &slack_event_icat_timer_cb,
                                       NULL, NULL);
}

/* ---- Video previews: first frame → PNG → /icat ---- */

#define SLACK_VIDEO_THUMB_SUFFIX ".frame"
#define SLACK_VIDEO_THUMB_TIMEOUT_MS 20000
#define SLACK_VIDEO_THUMB_MAX 640

/*
 * The path embeds the source video's mtime and size. weechat-icat caches
 * placements per path (it does not re-read the file), so a replaced video
 * must map to a new thumbnail path or the stale frame is re-placed forever.
 */
static int
slack_event_video_thumb_path(const char *video, char *out, size_t out_size)
{
    struct stat st;
    int n;

    if (!video || !video[0] || !out || out_size == 0)
        return 0;
    if (stat(video, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
        return 0;
    n = snprintf(out, out_size, "%s" SLACK_VIDEO_THUMB_SUFFIX "-%lld-%lld.png",
                 video, (long long)st.st_mtime, (long long)st.st_size);
    return (n > 0 && (size_t)n < out_size);
}

static int
slack_event_video_thumb_ready(const char *thumb)
{
    struct stat ts;

    if (!thumb || !thumb[0])
        return 0;
    return (stat(thumb, &ts) == 0 && S_ISREG(ts.st_mode) && ts.st_size > 0);
}

/* Drop older frames for this video (previous mtime/size, legacy name). */
static void
slack_event_video_thumb_prune(const char *video, const char *keep)
{
    char dir[1024];
    char prefix[1024];
    const char *slash;
    const char *keep_base;
    size_t dlen, plen;
    DIR *dp;
    struct dirent *de;

    if (!video || !keep)
        return;
    slash = strrchr(video, '/');
    if (!slash || slash == video)
        return;
    keep_base = strrchr(keep, '/');
    keep_base = keep_base ? keep_base + 1 : keep;
    dlen = (size_t)(slash - video);
    if (dlen + 1 >= sizeof(dir))
        return;
    memcpy(dir, video, dlen);
    dir[dlen] = '\0';
    snprintf(prefix, sizeof(prefix), "%s" SLACK_VIDEO_THUMB_SUFFIX, slash + 1);
    plen = strlen(prefix);
    if (plen == 0)
        return;

    dp = opendir(dir);
    if (!dp)
        return;
    while ((de = readdir(dp)) != NULL)
    {
        char full[2048];
        int n;

        if (strncmp(de->d_name, prefix, plen) != 0)
            continue;
        if (strcmp(de->d_name, keep_base) == 0)
            continue;
        n = snprintf(full, sizeof(full), "%s/%s", dir, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(full))
            continue;
        unlink(full);
    }
    closedir(dp);
}

/* ffmpeg is only needed for video frames; probe PATH once and cache. */
static int
slack_event_ffmpeg_available(void)
{
    static int cached = -1;
    const char *env;
    char *paths, *p, *next;
    char cand[768];
    struct stat st;

    if (cached >= 0)
        return cached;
    cached = 0;

    env = getenv("PATH");
    if (!env || !env[0])
        return 0;
    paths = strdup(env);
    if (!paths)
        return 0;

    for (p = paths; p; p = next)
    {
        next = strchr(p, ':');
        if (next)
            *next++ = '\0';
        if (!p[0])
            snprintf(cand, sizeof(cand), "./ffmpeg");
        else
            snprintf(cand, sizeof(cand), "%s/ffmpeg", p);
        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode) &&
            access(cand, X_OK) == 0)
        {
            cached = 1;
            break;
        }
        if (!next)
            break;
    }
    free(paths);
    return cached;
}

static void
slack_event_video_warn_no_ffmpeg(struct t_gui_buffer *buffer)
{
    static int warned;

    if (warned)
        return;
    warned = 1;
    weechat_printf(buffer,
                    "%sweeslack: video preview needs ffmpeg in PATH — "
                    "skipping video thumbnails",
                    weechat_prefix("error"));
}

static int
slack_event_video_preview_wanted(struct t_gui_buffer *buffer)
{
    if (!weechat_config_boolean(weeslack_config.icat_enabled))
        return 0;
    return slack_event_icat_available(buffer);
}

struct t_slack_video_thumb
{
    struct t_gui_buffer *buffer;
    char *video;
    char *thumb;
    struct t_slack_hist_gate *gate;
    int preview; /* 1 = /icat once the frame exists (live path) */
};

static int
slack_event_video_thumb_done(const void *pointer, void *data,
                              const char *command, int return_code,
                              const char *out, const char *err)
{
    struct t_slack_video_thumb *ctx = (void *)pointer;
    struct stat st;
    int ok = 0;

    (void)data;
    (void)command;
    (void)out;
    (void)err;

    if (!ctx)
        return WEECHAT_RC_OK;

    if (return_code == 0 && ctx->thumb &&
        stat(ctx->thumb, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
        ok = 1;
    if (!ok && ctx->thumb)
        unlink(ctx->thumb); /* partial frame */
    if (ok && ctx->preview && ctx->buffer &&
        slack_buffer_search(ctx->buffer))
        slack_event_try_icat_preview(ctx->buffer, ctx->thumb, "image/png");
    if (ok)
        slack_event_video_thumb_prune(ctx->video, ctx->thumb);

    if (ctx->gate)
        slack_event_hist_gate_done_one(ctx->gate);

    free(ctx->video);
    free(ctx->thumb);
    free(ctx);
    return WEECHAT_RC_OK;
}

/*
 * Extract the versioned <video>.frame-<mtime>-<size>.png with ffmpeg (first decoded frame).
 *
 * Returns 1 only when a background job started and took ownership of the
 * gate (the callback releases it). Returns 0 when nothing was started, so
 * the caller keeps/releases its own gate slot. History prep holds the gate
 * until the frame exists, so phase 2 can /icat right under the [file] line.
 */
static int
slack_event_video_thumb_start(struct t_gui_buffer *buffer, const char *video,
                               struct t_slack_hist_gate *gate, int preview)
{
    char thumb[1024];
    char scale[96];
    struct t_slack_video_thumb *ctx;
    struct t_hashtable *options;
    struct t_hook *hook;
    int sn;

    if (!video || !video[0])
        return 0;
    if (!slack_event_video_thumb_path(video, thumb, sizeof(thumb)))
        return 0;
    sn = snprintf(scale, sizeof(scale),
                  "scale=%d:%d:force_original_aspect_ratio=decrease",
                  SLACK_VIDEO_THUMB_MAX, SLACK_VIDEO_THUMB_MAX);
    if (sn < 0 || (size_t)sn >= sizeof(scale))
        return 0;

    if (slack_event_video_thumb_ready(thumb))
    {
        slack_event_video_thumb_prune(video, thumb);
        if (preview && buffer)
            slack_event_try_icat_preview(buffer, thumb, "image/png");
        return 0;
    }

    if (!slack_event_ffmpeg_available())
    {
        slack_event_video_warn_no_ffmpeg(buffer);
        return 0;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
        return 0;
    ctx->buffer = buffer;
    ctx->video = strdup(video);
    ctx->thumb = strdup(thumb);
    ctx->gate = gate;
    ctx->preview = preview ? 1 : 0;
    if (!ctx->video || !ctx->thumb)
    {
        free(ctx->video);
        free(ctx->thumb);
        free(ctx);
        return 0;
    }

    options = weechat_hashtable_new(16, WEECHAT_HASHTABLE_STRING,
                                    WEECHAT_HASHTABLE_STRING, NULL, NULL);
    if (!options)
    {
        free(ctx->thumb);
        free(ctx);
        return 0;
    }
    /* Explicit argv: paths with spaces/quotes stay literal. */
    weechat_hashtable_set(options, "arg1", "-nostdin");
    weechat_hashtable_set(options, "arg2", "-y");
    weechat_hashtable_set(options, "arg3", "-v");
    weechat_hashtable_set(options, "arg4", "error");
    weechat_hashtable_set(options, "arg5", "-i");
    weechat_hashtable_set(options, "arg6", video);
    weechat_hashtable_set(options, "arg7", "-frames:v");
    weechat_hashtable_set(options, "arg8", "1");
    weechat_hashtable_set(options, "arg9", "-an");
    weechat_hashtable_set(options, "arg10", "-vf");
    weechat_hashtable_set(options, "arg11", scale);
    weechat_hashtable_set(options, "arg12", thumb);

    hook = weechat_hook_process_hashtable("ffmpeg", options,
                                            SLACK_VIDEO_THUMB_TIMEOUT_MS,
                                            &slack_event_video_thumb_done,
                                            ctx, NULL);
    weechat_hashtable_free(options);
    if (!hook)
    {
        free(ctx->thumb);
        free(ctx);
        return 0;
    }
    return 1;
}

static void
slack_event_try_icat_preview(struct t_gui_buffer *buffer, const char *path,
                              const char *mimetype)
{
    unsigned int pw, ph, cols, rows;
    char cmd[1024];
    char abs_path[768];
    char path_safe[768];
    const char *use_path;
    size_t i, j;
    struct stat st;
    struct t_slack_icat_job *job;

    if (!path || !path[0] || !buffer)
        return;
    if (weeslack_plugin_unloading)
        return;
    if (!weechat_config_boolean(weeslack_config.icat_enabled))
        return;
    if (!slack_event_is_image_mime(mimetype) &&
        !slack_event_is_image_path(path))
    {
        char thumb[1024];

        /*
         * Videos preview as their extracted first frame. History prep /
         * live download creates the versioned <video>.frame-*.png; without
         * it there is nothing to show yet.
         */
        if (!slack_event_is_video(path, mimetype))
            return;
        if (!slack_event_video_thumb_path(path, thumb, sizeof(thumb)))
            return;
        if (!slack_event_video_thumb_ready(thumb))
            return; /* prep/download rebuilds stale frames */
        path = thumb;
        mimetype = "image/png";
    }
    /* Buffer must still be a live weeslack buffer (not freed/reused). */
    if (!slack_buffer_search(buffer))
        return;
    if (!slack_event_icat_available(buffer))
        return;

    /*
     * weechat-icat does os.path.isfile(path) on the raw positional arg.
     * Do NOT wrap in quotes — they become part of the path and the open
     * fails silently under -quiet.
     */
    use_path = path;
    if (realpath(path, abs_path))
        use_path = abs_path;
    if (stat(use_path, &st) != 0 || !S_ISREG(st.st_mode))
        return;

    /* Drop control chars / quotes that would confuse icat option parsing. */
    j = 0;
    for (i = 0; use_path[i] && j + 1 < sizeof(path_safe); i++)
    {
        if (use_path[i] == '"' || use_path[i] == '\n' || use_path[i] == '\r')
            continue;
        path_safe[j++] = use_path[i];
    }
    path_safe[j] = '\0';
    if (!path_safe[0])
        return;

    slack_event_read_image_dimensions(path_safe, &pw, &ph);
    cols = 40;
    if (pw == 0 || ph == 0)
        rows = 10;
    else
    {
        rows = (unsigned int)(((double)cols * (double)ph / (double)pw) + 0.5);
        if (rows < 1)
            rows = 1;
        if (rows > 20)
            rows = 20;
    }

    /* Spaces in the path are fine: icat rejoins non-option tokens. */
    snprintf(cmd, sizeof(cmd),
             "/icat -print_immediately -quiet -columns %u -rows %u %s",
             cols, rows, path_safe);

    /*
     * History phase-2 / batched paint set g_icat_immediate so Kitty places
     * the graphic under the just-printed [file] line. Elsewhere (live
     * download_done, nested handlers) defer one tick to avoid CPython reentry.
     */
    if (g_icat_immediate)
    {
        weechat_command(buffer, cmd);
        return;
    }

    job = calloc(1, sizeof(*job));
    if (!job)
        return;
    job->buffer = buffer;
    job->cmd = strdup(cmd);
    if (!job->cmd)
    {
        free(job);
        return;
    }
    if (g_icat_tail)
        g_icat_tail->next = job;
    else
        g_icat_head = job;
    g_icat_tail = job;
    job->next = NULL;
    slack_event_icat_queue_ensure_timer();
}

/*
 * Preview an attachment that is already on disk: images go straight to
 * /icat; videos ensure the (versioned) first-frame thumbnail first.
 * Returns 1 when a thumbnail job took ownership of the gate.
 */
static int
slack_event_preview_local_file(struct t_gui_buffer *buffer, const char *path,
                                const char *mimetype,
                                struct t_slack_hist_gate *gate)
{
    if (slack_event_is_video(path, mimetype) &&
        slack_event_video_preview_wanted(buffer))
        return slack_event_video_thumb_start(buffer, path, gate,
                                              gate ? 0 : 1);
    slack_event_try_icat_preview(buffer, path, mimetype);
    return 0;
}

/* ---- Custom emoji → cache + /icat (when look.icat_enabled + /icat) ----
 * WeeChat chat lines are text; graphics use Kitty via /icat (same as files).
 * Gate: look.icat_enabled AND /icat registered (probe, one-time warn).
 */

struct t_slack_emoji_icat_ctx
{
    struct t_gui_buffer *buffer;
    char *path;
    char *name;
};

/* Compact tile for custom emoji (not full attachment size). */
static void
slack_event_icat_emoji_tile(struct t_gui_buffer *buffer, const char *path,
                            const char *shortcode)
{
    unsigned int pw, ph, cols, rows;
    char cmd[1024], abs_path[768], path_safe[768];
    const char *use_path;
    size_t pi, pj;
    struct stat st;

    if (!buffer || !path || !path[0])
        return;
    if (!weechat_config_boolean(weeslack_config.icat_enabled))
        return;
    if (!slack_event_icat_available(buffer))
        return;

    use_path = path;
    if (realpath(path, abs_path))
        use_path = abs_path;
    if (stat(use_path, &st) != 0 || !S_ISREG(st.st_mode))
        return;
    pj = 0;
    for (pi = 0; use_path[pi] && pj + 1 < sizeof(path_safe); pi++)
    {
        if (use_path[pi] == '"' || use_path[pi] == '\n' || use_path[pi] == '\r')
            continue;
        path_safe[pj++] = use_path[pi];
    }
    path_safe[pj] = '\0';
    if (!path_safe[0])
        return;

    slack_event_read_image_dimensions(path_safe, &pw, &ph);
    cols = 4;
    if (pw == 0 || ph == 0)
        rows = 2;
    else
    {
        rows = (unsigned int)(((double)cols * (double)ph / (double)pw) + 0.5);
        if (rows < 1)
            rows = 1;
        if (rows > 4)
            rows = 4;
    }

    if (shortcode && shortcode[0])
        weechat_printf(buffer, "%s:%s:",
                        weechat_prefix("network"), shortcode);
    /* No quotes around path — icat treats them as part of the filename. */
    snprintf(cmd, sizeof(cmd),
             "/icat -print_immediately -quiet -columns %u -rows %u %s",
             cols, rows, path_safe);
    weechat_command(buffer, cmd);
}

static void
slack_event_emoji_icat_done(void *user_data, int ok, long http_code)
{
    struct t_slack_emoji_icat_ctx *ctx = user_data;

    (void)http_code;
    if (!ctx)
        return;
    if (ok && ctx->path && ctx->buffer)
        slack_event_icat_emoji_tile(ctx->buffer, ctx->path, ctx->name);
    else if (!ok && ctx->path)
        unlink(ctx->path); /* incomplete download */
    free(ctx->path);
    free(ctx->name);
    free(ctx);
}

static int
slack_event_emoji_cache_path(struct t_weeslack_workspace *workspace,
                             const char *name, const char *url,
                             char *out, size_t out_sz)
{
    const char *data_dir, *wskey, *ext;
    char dir[512];
    char safe[96];
    size_t i, j;
    const char *dot, *q;

    if (!name || !name[0] || !out || out_sz < 32)
        return 0;

    data_dir = weechat_info_get("weechat_data_dir", "");
    if (!data_dir || !data_dir[0])
        data_dir = weechat_info_get("weechat_dir", "");
    if (!data_dir || !data_dir[0])
        return 0;

    wskey = "default";
    if (workspace)
    {
        if (workspace->domain && workspace->domain[0])
            wskey = workspace->domain;
        else if (workspace->id && workspace->id[0])
            wskey = workspace->id;
    }

    j = 0;
    for (i = 0; name[i] && j + 1 < sizeof(safe); i++)
    {
        char c = name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '+')
            safe[j++] = c;
        else
            safe[j++] = '_';
    }
    safe[j] = '\0';
    if (!safe[0])
        return 0;

    ext = ".png";
    if (url)
    {
        q = strchr(url, '?');
        dot = NULL;
        for (i = 0; url[i] && (!q || &url[i] < q); i++)
        {
            if (url[i] == '.')
                dot = &url[i];
        }
        if (dot)
        {
            if (strncmp(dot, ".gif", 4) == 0 || strncmp(dot, ".GIF", 4) == 0)
                ext = ".gif";
            else if (strncmp(dot, ".jpg", 4) == 0 ||
                     strncmp(dot, ".jpeg", 5) == 0)
                ext = ".jpg";
            else if (strncmp(dot, ".webp", 5) == 0)
                ext = ".webp";
        }
    }

    snprintf(dir, sizeof(dir), "%s/weeslack/emoji/%s", data_dir, wskey);
    weechat_mkdir_parents(dir, 0755);
    snprintf(out, out_sz, "%s/%s%s", dir, safe, ext);
    return 1;
}

/*
 * Scan message text for :custom: shortcodes whose value is an image URL.
 * Cache under data_dir/weeslack/emoji/ and /icat when available.
 * Live messages only (caller); max 4 distinct emoji per message.
 */
static void
slack_event_custom_emoji_icat(struct t_weeslack_workspace *workspace,
                              struct t_gui_buffer *buffer,
                              const char *text)
{
    const char *src;
    int shown = 0;
    char seen[4][64];
    int n_seen = 0;

    if (!workspace || !buffer || !text || !text[0])
        return;
    if (!weechat_config_boolean(weeslack_config.icat_enabled))
        return;
    if (!slack_event_icat_available(buffer))
        return;

    src = text;
    while (*src && shown < 4)
    {
        const char *end;
        char shortcode[64];
        size_t sc_len, i;
        const char *custom, *url;
        char path[768];
        struct stat st;
        int already = 0;
        int valid = 1;

        if (*src != ':')
        {
            src++;
            continue;
        }
        end = strchr(src + 1, ':');
        if (!end || end <= src + 1 || (end - src - 1) >= 64)
        {
            src++;
            continue;
        }
        sc_len = (size_t)(end - src - 1);
        memcpy(shortcode, src + 1, sc_len);
        shortcode[sc_len] = '\0';
        src = end + 1;

        for (i = 0; i < sc_len; i++)
        {
            char c = shortcode[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '+' || c == '-'))
            {
                valid = 0;
                break;
            }
        }
        if (!valid)
            continue;

        for (i = 0; i < (size_t)n_seen; i++)
        {
            if (strcmp(seen[i], shortcode) == 0)
            {
                already = 1;
                break;
            }
        }
        if (already)
            continue;

        custom = slack_custom_emoji_lookup(workspace, shortcode);
        if (!custom || !custom[0])
            continue;
        if (strncmp(custom, "alias:", 6) == 0)
        {
            custom = slack_custom_emoji_lookup(workspace, custom + 6);
            if (!custom || !custom[0])
                continue;
        }
        if (strncmp(custom, "http://", 7) != 0 &&
            strncmp(custom, "https://", 8) != 0)
            continue;
        url = custom;

        if (n_seen < 4)
        {
            snprintf(seen[n_seen], sizeof(seen[n_seen]), "%s", shortcode);
            n_seen++;
        }

        if (!slack_event_emoji_cache_path(workspace, shortcode, url,
                                          path, sizeof(path)))
            continue;

        if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
        {
            slack_event_icat_emoji_tile(buffer, path, shortcode);
            shown++;
            continue;
        }

        {
            struct t_slack_emoji_icat_ctx *ctx =
                calloc(1, sizeof(*ctx));
            if (!ctx)
                continue;
            ctx->buffer = buffer;
            ctx->path = strdup(path);
            ctx->name = strdup(shortcode);
            if (!ctx->path)
            {
                free(ctx->name);
                free(ctx);
                continue;
            }
            /* Public CDN; no auth required for most custom emoji. */
            if (!slack_http_curl_get_file(url, path, NULL, NULL,
                                          slack_event_emoji_icat_done, ctx))
            {
                free(ctx->path);
                free(ctx->name);
                free(ctx);
            }
            else
                shown++;
        }
    }
}

/* Defined with download pending queue (history multi-slot deferral). */
static void slack_event_dl_pending_pump(void);

static void slack_event_history_phase2_print(struct t_slack_hist_gate *gate);

static void
slack_event_hist_gate_done_one(struct t_slack_hist_gate *gate)
{
    if (!gate)
        return;
    if (gate->remaining > 0)
        gate->remaining--;
    if (gate->remaining <= 0)
        slack_event_history_phase2_print(gate);
}

char *
slack_event_file_tag(const char *path)
{
    const char *prefix = "weeslack_file_";
    size_t len, offset;
    char *tag;
    if (!path || path[0] != '/')
        return NULL;
    len = strlen(path);
    if (len > 4096)
        return NULL;
    offset = strlen(prefix);
    tag = calloc(offset + len * 2 + 1, 1);
    if (!tag)
        return NULL;
    memcpy(tag, prefix, offset);
    for (size_t i = 0; i < len; i++)
    {
        unsigned char c = (unsigned char)path[i];
        tag[offset + i * 2] = "0123456789abcdef"[c >> 4];
        tag[offset + i * 2 + 1] = "0123456789abcdef"[c & 15];
    }
    return tag;
}

static int
slack_event_open_file_done(const void *pointer, void *data,
                           const char *command, int return_code,
                           const char *out, const char *err)
{
    (void)pointer; (void)data; (void)command; (void)out; (void)err;
    if (return_code == WEECHAT_HOOK_PROCESS_ERROR || return_code > 0)
        weechat_printf(NULL, "%sweeslack: xdg-open failed (%d)",
                        weechat_prefix("error"), return_code);
    return WEECHAT_RC_OK;
}

/*
 * icat tags its preview lines with the image path it was handed, which for
 * videos is the generated <video>.frame-<mtime>-<size>.png. Clicking that
 * preview should open the video, not the thumbnail. Returns a newly
 * allocated video path when `path` is one of our thumbnails and the source
 * exists, else NULL.
 */
static char *
slack_event_video_from_thumb_path(const char *path)
{
    const char *p, *last = NULL;
    char *video;
    size_t vlen;
    struct stat st;

    if (!path || path[0] != '/')
        return NULL;

    for (p = strstr(path, ".frame"); p; p = strstr(p + 1, ".frame"))
        last = p;
    if (!last)
        return NULL;

    /* Legacy `.frame.png`, or `.frame-<mtime>-<size>.png`. */
    if (strcmp(last, ".frame.png") != 0)
    {
        const char *q = last + strlen(".frame-");

        if (*q < '0' || *q > '9')
            return NULL;
        while (*q >= '0' && *q <= '9')
            q++;
        if (*q != '-')
            return NULL;
        q++;
        if (*q < '0' || *q > '9')
            return NULL;
        while (*q >= '0' && *q <= '9')
            q++;
        if (strcmp(q, ".png") != 0)
            return NULL;
    }

    vlen = (size_t)(last - path);
    if (vlen == 0)
        return NULL;
    video = malloc(vlen + 1);
    if (!video)
        return NULL;
    memcpy(video, path, vlen);
    video[vlen] = '\0';
    if (stat(video, &st) != 0 || !S_ISREG(st.st_mode))
    {
        free(video);
        return NULL;
    }
    return video;
}

int
slack_event_open_file_from_tags(struct t_gui_buffer *buffer, const char *tags)
{
    const char *entry = tags;
    const char *prefix = "weeslack_file_";
    size_t prefix_len = strlen(prefix);
    if (!tags)
        return 0;
    while (*entry)
    {
        size_t len = strcspn(entry, ",");
        if (len > prefix_len && strncmp(entry, prefix, prefix_len) == 0)
        {
            size_t bytes = (len - prefix_len) / 2;
            char *path;
            struct stat st;
            struct t_hashtable *options;
            struct t_hook *hook;
            if ((len - prefix_len) % 2 || bytes > 4096)
                return 1;
            path = calloc(bytes + 1, 1);
            if (!path)
                return 1;
            for (size_t i = 0; i < bytes; i++)
            {
                unsigned char value = 0;
                for (size_t digit = 0; digit < 2; digit++)
                {
                    char c = entry[prefix_len + i * 2 + digit];
                    int n = c >= '0' && c <= '9' ? c - '0' :
                        c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
                    if (n < 0)
                    {
                        free(path);
                        return 1;
                    }
                    value = (unsigned char)(value * 16 + n);
                }
                if (!value)
                {
                    free(path);
                    return 1;
                }
                path[i] = (char)value;
            }
            if (path[0] == '/')
            {
                char *video = slack_event_video_from_thumb_path(path);

                if (video)
                {
                    free(path);
                    path = video;
                }
            }
            if (path[0] != '/' || stat(path, &st) != 0 || !S_ISREG(st.st_mode))
            {
                weechat_printf(buffer, "%sweeslack: attachment file is unavailable",
                                weechat_prefix("error"));
                free(path);
                return 1;
            }
            options = weechat_hashtable_new(8, WEECHAT_HASHTABLE_STRING,
                                            WEECHAT_HASHTABLE_STRING, NULL, NULL);
            if (!options)
            {
                free(path);
                return 1;
            }
            /* Explicit argv keeps spaces and shell characters literal. */
            weechat_hashtable_set(options, "arg1", path);
            hook = weechat_hook_process_hashtable("xdg-open", options, 30000,
                            slack_event_open_file_done, NULL, NULL);
            weechat_hashtable_free(options);
            free(path);
            if (!hook)
                weechat_printf(buffer, "%sweeslack: could not start xdg-open",
                                weechat_prefix("error"));
            return 1;
        }
        entry += len;
        if (*entry == ',')
            entry++;
    }
    return 0;
}

/* Keep saved attachments discoverable without adding a new notification. */
static void
slack_event_download_show_path(struct t_gui_buffer *buffer, const char *path)
{
    if (!path || !path[0])
        return;
    /* An asynchronous download can outlive the originating channel buffer. */
    if (buffer && !slack_buffer_search(buffer))
        buffer = NULL;
    {
        char *file_tag = slack_event_file_tag(path);
        char *tags = NULL;
        if (file_tag)
        {
            size_t len = strlen(file_tag) + sizeof("notify_none,no_highlight,");
            tags = calloc(len, 1);
            if (tags)
                snprintf(tags, len, "notify_none,no_highlight,%s", file_tag);
        }
        weechat_printf_date_tags(buffer, 0, tags ? tags : "notify_none,no_highlight",
                                "%sweeslack: saved attachment: %s",
                                weechat_prefix("network"), path);
        free(tags);
        free(file_tag);
    }
}

static void
slack_event_download_done(void *user_data, int ok, long http_code)
{
    struct t_slack_dl_ctx *ctx = user_data;
    struct t_slack_hist_gate *gate = NULL;
    int thumb_job = 0;

    if (!ctx)
        return;

    gate = ctx->hist_gate;

    if (ok)
    {
        int is_video = slack_event_is_video(ctx->path, ctx->mimetype);

        /* History prep reports paths when its messages are painted later. */
        if (!ctx->hist_gate)
            slack_event_download_show_path(ctx->buffer, ctx->path);
        /*
         * Kitty preview only after local file exists (Slack needs auth).
         * Videos show an ffmpeg first-frame thumbnail instead. History
         * prep hands the gate to the thumbnail job so phase 2 can /icat
         * under the [file] line in order.
         */
        if (is_video && (ctx->hist_gate || !ctx->skip_icat) &&
            slack_event_video_preview_wanted(ctx->buffer))
        {
            thumb_job = slack_event_video_thumb_start(
                ctx->buffer, ctx->path, ctx->hist_gate, ctx->hist_gate ? 0 : 1);
        }
        else if (!ctx->skip_icat)
            slack_event_try_icat_preview(ctx->buffer, ctx->path, ctx->mimetype);
    }
    else
    {
        if (ctx->path)
            unlink(ctx->path);
        if (!ctx->quiet)
        {
            weechat_printf(ctx->buffer ? ctx->buffer : NULL,
                            "%sweeslack: download failed (HTTP %ld)",
                            weechat_prefix("error"), http_code);
        }
    }

    free(ctx->path);
    free(ctx->mimetype);
    free(ctx);

    /* Start any downloads that waited for a multi slot. */
    slack_event_dl_pending_pump();

    if (gate && !thumb_job)
        slack_event_hist_gate_done_one(gate);
}

/* Sanitize a single path component (origin or filename). */
static void
slack_event_sanitize_path_component(char *s)
{
    if (!s)
        return;
    for (; *s; s++)
    {
        if (*s == '/' || *s == '\\' || (unsigned char)*s < 32)
            *s = '_';
    }
    /* Reject . / .. after sanitize (checked by callers via helper below). */
}

static int
slack_event_path_component_ok(const char *s)
{
    if (!s || !s[0])
        return 0;
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0)
        return 0;
    return 1;
}

/* Only send Authorization to Slack file hosts. */
static int
slack_event_url_allows_auth(const char *url)
{
    const char *host;
    size_t hlen;
    if (!url)
        return 0;
    if (strncmp(url, "https://", 8) != 0)
        return 0;
    host = url + 8;
    {
        const char *end = strchr(host, '/');
        hlen = end ? (size_t)(end - host) : strlen(host);
    }
    if (hlen == 0 || hlen >= 256)
        return 0;
    {
        char h[256];
        memcpy(h, host, hlen);
        h[hlen] = '\0';
        /* files.slack.com, *.slack.com, *.slack-files.com, slack-files.com */
        if (strcmp(h, "files.slack.com") == 0 ||
            strcmp(h, "slack-files.com") == 0)
            return 1;
        if (hlen > 10 && strcmp(h + hlen - 10, ".slack.com") == 0)
            return 1;
        if (hlen > 16 && strcmp(h + hlen - 16, ".slack-files.com") == 0)
            return 1;
    }
    return 0;
}

/*
 * Preferred on-disk name for a Slack file attachment.
 *
 * Many uploads share basenames like "image.png". Reuse-by-preferred-name
 * must not collide — prefix with the Slack file id (unique per file).
 * Result: F0ABC_image.png so history/live /icat maps 1:1.
 */
static void
slack_event_file_preferred_name(char *out, size_t out_size,
                                const char *file_id,
                                const char *name,
                                const char *title,
                                const char *filetype)
{
    char base[200];

    if (!out || out_size == 0)
        return;
    out[0] = '\0';
    base[0] = '\0';

    if (name && name[0])
        snprintf(base, sizeof(base), "%s", name);
    else if (title && title[0])
    {
        if (filetype && filetype[0] && !strstr(title, filetype))
            snprintf(base, sizeof(base), "%s.%s", title, filetype);
        else
            snprintf(base, sizeof(base), "%s", title);
    }

    if (file_id && file_id[0] && base[0])
        snprintf(out, out_size, "%s_%s", file_id, base);
    else if (file_id && file_id[0])
        snprintf(out, out_size, "%s", file_id);
    else if (base[0])
        snprintf(out, out_size, "%s", base);
}

/*
 * Layout (Xepher-style):
 *   <root>/weeslack/<origin>/<YYYY-MM-DD>/<file>
 * root = look.download_path, else $XDG_DOWNLOAD_DIR, else ~/Downloads
 */
static int
slack_event_download_build_path(char *path, size_t path_size,
                                const char *origin,
                                const char *preferred_name,
                                const char *url)
{
    const char *dir_cfg, *xdg, *home;
    char root[384];
    char origin_s[160];
    char name_s[256];
    char date_s[32];
    char dir[640];
    time_t now;
    struct tm tm_now;
    struct stat st;
    int suffix;

    if (!path || path_size < 32)
        return 0;

    dir_cfg = weechat_config_string(weeslack_config.download_path);
    if (dir_cfg && dir_cfg[0])
        snprintf(root, sizeof(root), "%s", dir_cfg);
    else
    {
        xdg = getenv("XDG_DOWNLOAD_DIR");
        if (xdg && xdg[0])
            snprintf(root, sizeof(root), "%s", xdg);
        else
        {
            home = getenv("HOME");
            snprintf(root, sizeof(root), "%s/Downloads",
                     home ? home : "/tmp");
        }
    }

    /* strip trailing slashes from root */
    {
        size_t n = strlen(root);
        while (n > 1 && root[n - 1] == '/')
            root[--n] = '\0';
    }

    if (origin && origin[0])
        snprintf(origin_s, sizeof(origin_s), "%s", origin);
    else
        snprintf(origin_s, sizeof(origin_s), "misc");
    slack_event_sanitize_path_component(origin_s);
    if (!slack_event_path_component_ok(origin_s))
        snprintf(origin_s, sizeof(origin_s), "misc");

    now = time(NULL);
    if (localtime_r(&now, &tm_now))
        snprintf(date_s, sizeof(date_s), "%04d-%02d-%02d",
                 tm_now.tm_year + 1900,
                 tm_now.tm_mon + 1,
                 tm_now.tm_mday);
    else
        snprintf(date_s, sizeof(date_s), "unknown");

    /* preferred filename, else URL basename */
    name_s[0] = '\0';
    if (preferred_name && preferred_name[0])
        snprintf(name_s, sizeof(name_s), "%s", preferred_name);
    else if (url && url[0])
    {
        const char *base = strrchr(url, '/');
        const char *q;
        size_t blen;

        base = base ? base + 1 : url;
        q = strchr(base, '?');
        blen = q ? (size_t)(q - base) : strlen(base);
        if (blen == 0)
            snprintf(name_s, sizeof(name_s), "download.bin");
        else
        {
            if (blen >= sizeof(name_s))
                blen = sizeof(name_s) - 1;
            memcpy(name_s, base, blen);
            name_s[blen] = '\0';
        }
    }
    if (!name_s[0])
        snprintf(name_s, sizeof(name_s), "download.bin");
    slack_event_sanitize_path_component(name_s);
    if (!slack_event_path_component_ok(name_s))
        snprintf(name_s, sizeof(name_s), "download.bin");

    /* <root>/weeslack/<origin>/<YYYY-MM-DD> */
    snprintf(dir, sizeof(dir), "%s/weeslack/%s/%s", root, origin_s, date_s);
    weechat_mkdir_parents(dir, 0755);

    if (snprintf(path, path_size, "%s/%s", dir, name_s) >= (int)path_size)
        return 0;

    /* uniqueness: file, file.1, file.2, … (Xepher-style) */
    suffix = 1;
    while (stat(path, &st) == 0 && suffix < 10000)
    {
        if (snprintf(path, path_size, "%s/%s.%d", dir, name_s, suffix) >=
            (int)path_size)
            return 0;
        suffix++;
    }

    return 1;
}

/*
 * When multi is full, quiet auto-downloads used to drop. Queue them and
 * start as slots free (history can enqueue many images at once).
 */
struct t_slack_dl_pending
{
    struct t_weeslack_workspace *workspace;
    char *url;
    char *path;
    char *auth;
    char *cookie;
    char *mimetype;
    struct t_gui_buffer *buffer;
    int quiet;
    int skip_icat;
    struct t_slack_hist_gate *hist_gate;
    struct t_slack_dl_pending *next;
};

static struct t_slack_dl_pending *g_dl_pending_head = NULL;
static struct t_slack_dl_pending *g_dl_pending_tail = NULL;
static struct t_hook *g_dl_pending_timer = NULL;

static void slack_event_dl_pending_pump(void);

static void
slack_event_dl_pending_free(struct t_slack_dl_pending *p)
{
    if (!p)
        return;
    free(p->url);
    free(p->path);
    free(p->auth);
    free(p->cookie);
    free(p->mimetype);
    free(p);
}

static int
slack_event_dl_pending_timer_cb(const void *pointer, void *data,
                                 int remaining_calls)
{
    (void)pointer;
    (void)data;
    (void)remaining_calls;
    slack_event_dl_pending_pump();
    if (!g_dl_pending_head)
    {
        if (g_dl_pending_timer)
        {
            weechat_unhook(g_dl_pending_timer);
            g_dl_pending_timer = NULL;
        }
        return WEECHAT_RC_ERROR;
    }
    return WEECHAT_RC_OK;
}

static void
slack_event_dl_pending_ensure_timer(void)
{
    if (g_dl_pending_timer || !g_dl_pending_head)
        return;
    g_dl_pending_timer = weechat_hook_timer(
        150, 0, 0, &slack_event_dl_pending_timer_cb, NULL, NULL);
}

static void
slack_event_dl_pending_pump(void)
{
    while (g_dl_pending_head && slack_http_multi_slots_free() > 0)
    {
        struct t_slack_dl_pending *p = g_dl_pending_head;
        struct t_slack_dl_ctx *ctx;

        g_dl_pending_head = p->next;
        if (!g_dl_pending_head)
            g_dl_pending_tail = NULL;

        ctx = calloc(1, sizeof(*ctx));
        if (!ctx || !p->workspace || !p->url || !p->path)
        {
            slack_event_dl_pending_free(p);
            free(ctx);
            continue;
        }
        ctx->workspace = p->workspace;
        ctx->path = strdup(p->path);
        ctx->buffer = p->buffer;
        ctx->mimetype = p->mimetype ? strdup(p->mimetype) : NULL;
        ctx->quiet = p->quiet;
        ctx->skip_icat = p->skip_icat;
        ctx->hist_gate = p->hist_gate;
        if (!ctx->path)
        {
            free(ctx->mimetype);
            free(ctx);
            if (p->hist_gate)
                slack_event_hist_gate_done_one(p->hist_gate);
            slack_event_dl_pending_free(p);
            continue;
        }

        if (!slack_http_curl_get_file_ws(p->workspace, p->url, p->path,
                                           p->auth, p->cookie,
                                           slack_event_download_done, ctx,
                                           NULL))
        {
            /* Still full or start failed — requeue front and stop. */
            free(ctx->path);
            free(ctx->mimetype);
            free(ctx);
            p->next = g_dl_pending_head;
            g_dl_pending_head = p;
            if (!g_dl_pending_tail)
                g_dl_pending_tail = p;
            break;
        }
        slack_event_dl_pending_free(p);
    }
    if (!g_dl_pending_head && g_dl_pending_timer)
    {
        weechat_unhook(g_dl_pending_timer);
        g_dl_pending_timer = NULL;
    }
}

static void
slack_event_download_file_ex(struct t_weeslack_workspace *workspace,
                              const char *url,
                              struct t_gui_buffer *buffer,
                              const char *origin,
                              const char *preferred_name,
                              const char *mimetype,
                              int quiet,
                              int skip_icat,
                              struct t_slack_hist_gate *hist_gate)
{
    char path[768];
    char auth[512];
    char cookie_h[512];
    const char *cookie = NULL;
    struct t_slack_dl_ctx *ctx;
    struct stat st;

    if (!workspace || !url || !url[0] || !workspace->token)
    {
        if (hist_gate)
            slack_event_hist_gate_done_one(hist_gate);
        return;
    }

    if (!slack_event_download_build_path(path, sizeof(path), origin,
                                          preferred_name, url))
    {
        if (hist_gate)
            slack_event_hist_gate_done_one(hist_gate);
        return;
    }

    /*
     * If we already have this preferred name (history re-fetch), reuse it
     * for /icat instead of downloading another .1/.2 copy.
     */
    if (preferred_name && preferred_name[0])
    {
        char existing[768];
        char name_s[256];
        char *slash;
        size_t dlen;

        snprintf(existing, sizeof(existing), "%s", path);
        slash = strrchr(existing, '/');
        if (slash && slash > existing)
        {
            dlen = (size_t)(slash - existing);
            snprintf(name_s, sizeof(name_s), "%s", preferred_name);
            slack_event_sanitize_path_component(name_s);
            if (dlen + 1 + strlen(name_s) + 1 <= sizeof(existing))
            {
                existing[dlen] = '\0';
                snprintf(existing + dlen, sizeof(existing) - dlen, "/%s",
                         name_s);
                if (stat(existing, &st) == 0 && S_ISREG(st.st_mode) &&
                    st.st_size > 0)
                {
                    int thumb_holds_gate = 0;

                    if (!hist_gate)
                        slack_event_download_show_path(buffer, existing);
                    if (!skip_icat)
                        thumb_holds_gate = slack_event_preview_local_file(
                            buffer, existing, mimetype, hist_gate);
                    /*
                     * History prep (skip_icat + gate): file already on disk —
                     * do not count as in-flight (caller never reserved a slot).
                     */
                    if (hist_gate && !skip_icat && !thumb_holds_gate)
                        slack_event_hist_gate_done_one(hist_gate);
                    return;
                }
            }
        }
    }
    else if (stat(path, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0)
    {
        int thumb_holds_gate = 0;

        if (!hist_gate)
            slack_event_download_show_path(buffer, path);
        if (!skip_icat)
            thumb_holds_gate = slack_event_preview_local_file(buffer, path,
                                                                mimetype,
                                                                hist_gate);
        if (hist_gate && !skip_icat && !thumb_holds_gate)
            slack_event_hist_gate_done_one(hist_gate);
        return;
    }

    ctx = calloc(1, sizeof(*ctx));
    if (!ctx)
    {
        if (hist_gate)
            slack_event_hist_gate_done_one(hist_gate);
        return;
    }
    ctx->workspace = workspace;
    ctx->path = strdup(path);
    ctx->buffer = buffer;
    ctx->mimetype = (mimetype && mimetype[0]) ? strdup(mimetype) : NULL;
    ctx->quiet = quiet ? 1 : 0;
    ctx->skip_icat = skip_icat ? 1 : 0;
    ctx->hist_gate = hist_gate;
    if (!ctx->path)
    {
        free(ctx->mimetype);
        free(ctx);
        if (hist_gate)
            slack_event_hist_gate_done_one(hist_gate);
        return;
    }

    /* Never exfiltrate Bearer to non-Slack hosts (remote-influenced URLs). */
    if (!slack_event_url_allows_auth(url))
    {
        if (hist_gate)
            slack_event_hist_gate_done_one(hist_gate);
        free(ctx->path);
        free(ctx->mimetype);
        free(ctx);
        return;
    }
    snprintf(auth, sizeof(auth), "Bearer %s", workspace->token);
    if (workspace->cookie && workspace->cookie[0])
    {
        snprintf(cookie_h, sizeof(cookie_h), "%s%s",
                 (strncmp(workspace->cookie, "d=", 2) == 0) ? "" : "d=",
                 workspace->cookie);
        cookie = cookie_h;
    }

    if (!slack_http_curl_get_file_ws(workspace, url, path, auth, cookie,
                                     slack_event_download_done, ctx, NULL))
    {
        /* Queue for when a multi slot frees (history dump). */
        struct t_slack_dl_pending *p = calloc(1, sizeof(*p));

        if (p)
        {
            p->workspace = workspace;
            p->url = strdup(url);
            p->path = strdup(path);
            p->auth = strdup(auth);
            p->cookie = cookie ? strdup(cookie) : NULL;
            p->mimetype = (mimetype && mimetype[0]) ? strdup(mimetype) : NULL;
            p->buffer = buffer;
            p->quiet = quiet ? 1 : 0;
            p->skip_icat = skip_icat ? 1 : 0;
            p->hist_gate = hist_gate;
            if (p->url && p->path && p->auth)
            {
                free(ctx->path);
                free(ctx->mimetype);
                free(ctx);
                if (g_dl_pending_tail)
                    g_dl_pending_tail->next = p;
                else
                    g_dl_pending_head = p;
                g_dl_pending_tail = p;
                p->next = NULL;
                slack_event_dl_pending_ensure_timer();
                return;
            }
            slack_event_dl_pending_free(p);
        }
        if (!quiet)
        {
            weechat_printf(buffer, "%sweeslack: could not start download",
                            weechat_prefix("error"));
        }
        free(ctx->path);
        free(ctx->mimetype);
        free(ctx);
        if (hist_gate)
            slack_event_hist_gate_done_one(hist_gate);
        return;
    }

    if (!quiet)
    {
        weechat_printf(buffer, "%sweeslack: downloading to %s ...",
                        weechat_prefix("network"), path);
    }
}

void
slack_event_download_file(struct t_weeslack_workspace *workspace,
                           const char *url,
                           struct t_gui_buffer *buffer,
                           const char *origin,
                           const char *preferred_name)
{
    slack_event_download_file_ex(workspace, url, buffer, origin,
                                  preferred_name, NULL, 0, 0, NULL);
}

void
slack_event_auto_download_message_files(struct t_weeslack_workspace *workspace,
                                         struct t_slack_channel *channel,
                                         struct json_object *msg_json,
                                         struct t_gui_buffer *buffer)
{
    struct json_object *files_obj = NULL;
    struct json_object *single_wrap = NULL;
    int free_wrap = 0;
    int count, i;
    char origin[192];
    const char *team, *ch_name;
    int auto_all, want_icat;

    if (!workspace || !msg_json)
        return;

    auto_all = weechat_config_boolean(weeslack_config.auto_download_files);
    want_icat = weechat_config_boolean(weeslack_config.icat_enabled);
    /* Images still download when only icat is on (private URLs need auth). */
    if (!auto_all && !want_icat)
        return;
    /* Don't start image fetches that will only fail/spam if /icat missing. */
    if (!auto_all && want_icat && !slack_event_icat_available(buffer))
        return;

    /*
     * Live RTM file_share uses "file": {...}; API history uses "files": [...].
     * Without the single-file path, auto-download + /icat never run for
     * typical upload events.
     */
    if (json_object_object_get_ex(msg_json, "files", &files_obj) &&
        json_object_is_type(files_obj, json_type_array))
    {
        /* as-is */
    }
    else if (json_object_object_get_ex(msg_json, "file", &files_obj) &&
             json_object_is_type(files_obj, json_type_object))
    {
        single_wrap = json_object_new_array();
        if (!single_wrap)
            return;
        json_object_array_add(single_wrap, json_object_get(files_obj));
        files_obj = single_wrap;
        free_wrap = 1;
    }
    else
        return;

    count = json_object_array_length(files_obj);
    if (count <= 0)
    {
        if (free_wrap)
            json_object_put(single_wrap);
        return;
    }

    team = workspace->name ? workspace->name : workspace->id;
    ch_name = (channel && channel->name) ? channel->name
        : ((channel && channel->id) ? channel->id : "misc");
    if (team && team[0])
        snprintf(origin, sizeof(origin), "%s.%s", team, ch_name);
    else
        snprintf(origin, sizeof(origin), "%s", ch_name);

    for (i = 0; i < count; i++)
    {
        struct json_object *f = json_object_array_get_idx(files_obj, i);
        struct json_object *obj, *mode_obj;
        const char *url = NULL;
        const char *title = NULL;
        const char *name = NULL;
        const char *filetype = NULL;
        const char *mimetype = NULL;
        const char *file_id = NULL;
        char preferred[256];
        int is_image;
        int self_recent = 0;
        int skip_icat = 0;

        if (!f)
            continue;
        if (json_object_object_get_ex(f, "mode", &mode_obj) &&
            json_object_get_string(mode_obj) &&
            strcmp(json_object_get_string(mode_obj), "tombstone") == 0)
            continue;

        /*
         * Own /upload already /icat'd from the local path. Still save a copy
         * under the download tree when auto_download is on; only suppress a
         * second Kitty graphic. If only icat is wanted, skip the fetch.
         */
        if (json_object_object_get_ex(f, "id", &obj))
        {
            file_id = json_object_get_string(obj);
            if (slack_event_is_recent_self_upload(file_id))
                self_recent = 1;
        }
        if (self_recent)
        {
            if (!auto_all)
                continue;
            skip_icat = 1;
        }

        if (json_object_object_get_ex(f, "url_private_download", &obj))
            url = json_object_get_string(obj);
        if ((!url || !url[0]) &&
            json_object_object_get_ex(f, "url_private", &obj))
            url = json_object_get_string(obj);
        /* Image thumbs as last resort (some shares omit private download). */
        if (!url || !url[0])
        {
            static const char *const thumb_keys[] = {
                "thumb_1024", "thumb_960", "thumb_720", "thumb_480",
                "thumb_360", "thumb_160", "thumb_80", NULL
            };
            int t;

            for (t = 0; thumb_keys[t]; t++)
            {
                if (json_object_object_get_ex(f, thumb_keys[t], &obj))
                {
                    url = json_object_get_string(obj);
                    if (url && url[0])
                        break;
                }
            }
        }
        if (!url || !url[0])
            continue;

        if (json_object_object_get_ex(f, "title", &obj))
            title = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "name", &obj))
            name = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "filetype", &obj))
            filetype = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "mimetype", &obj))
            mimetype = json_object_get_string(obj);

        slack_event_file_preferred_name(preferred, sizeof(preferred),
                                         file_id, name, title, filetype);

        is_image = slack_event_is_image_mime(mimetype) ||
                   slack_event_is_image_filetype(filetype) ||
                   slack_event_is_image_path(preferred[0] ? preferred : url) ||
                   slack_event_is_image_path(name ? name : "");

        if (!auto_all && !is_image)
            continue;

        /* Ensure download path has a recognizable image extension for icat. */
        if (is_image && preferred[0] && !slack_event_is_image_path(preferred) &&
            filetype && filetype[0] &&
            !strstr(preferred, filetype))
        {
            size_t flen = strlen(filetype);
            size_t blen = strlen(preferred);

            if (blen + 1 + flen < sizeof(preferred))
            {
                preferred[blen] = '.';
                memcpy(preferred + blen + 1, filetype, flen);
                preferred[blen + 1 + flen] = '\0';
            }
        }

        slack_event_download_file_ex(workspace, url, buffer, origin,
                                      preferred[0] ? preferred : NULL,
                                      mimetype, 1 /* quiet */, skip_icat,
                                      NULL);
    }

    if (free_wrap)
        json_object_put(single_wrap);
}

/*
 * History prep: same file selection as auto_download, but skip_icat and
 * hist_gate so phase 2 can print+preview under each message line.
 * Returns number of download slots reserved (in-flight + already-local).
 */
static int
slack_event_history_prep_message_files(struct t_weeslack_workspace *workspace,
                                        struct t_slack_channel *channel,
                                        struct json_object *msg_json,
                                        struct t_gui_buffer *buffer,
                                        struct t_slack_hist_gate *gate)
{
    struct json_object *files_obj = NULL;
    struct json_object *single_wrap = NULL;
    int free_wrap = 0;
    int count, i, n = 0;
    char origin[192];
    const char *team, *ch_name;
    int auto_all, want_icat;

    if (!workspace || !msg_json || !gate)
        return 0;

    auto_all = weechat_config_boolean(weeslack_config.auto_download_files);
    want_icat = weechat_config_boolean(weeslack_config.icat_enabled);
    if (!auto_all && !want_icat)
        return 0;
    if (!auto_all && want_icat && !slack_event_icat_available(buffer))
        return 0;

    if (json_object_object_get_ex(msg_json, "files", &files_obj) &&
        json_object_is_type(files_obj, json_type_array))
    {
    }
    else if (json_object_object_get_ex(msg_json, "file", &files_obj) &&
             json_object_is_type(files_obj, json_type_object))
    {
        single_wrap = json_object_new_array();
        if (!single_wrap)
            return 0;
        json_object_array_add(single_wrap, json_object_get(files_obj));
        files_obj = single_wrap;
        free_wrap = 1;
    }
    else
        return 0;

    count = json_object_array_length(files_obj);
    if (count <= 0)
    {
        if (free_wrap)
            json_object_put(single_wrap);
        return 0;
    }

    team = workspace->name ? workspace->name : workspace->id;
    ch_name = (channel && channel->name) ? channel->name
        : ((channel && channel->id) ? channel->id : "misc");
    if (team && team[0])
        snprintf(origin, sizeof(origin), "%s.%s", team, ch_name);
    else
        snprintf(origin, sizeof(origin), "%s", ch_name);

    for (i = 0; i < count; i++)
    {
        struct json_object *f = json_object_array_get_idx(files_obj, i);
        struct json_object *obj, *mode_obj;
        const char *url = NULL;
        const char *title = NULL;
        const char *name = NULL;
        const char *filetype = NULL;
        const char *mimetype = NULL;
        const char *file_id = NULL;
        char preferred[256];
        int is_image;
        int is_video;

        if (!f)
            continue;
        if (json_object_object_get_ex(f, "mode", &mode_obj) &&
            json_object_get_string(mode_obj) &&
            strcmp(json_object_get_string(mode_obj), "tombstone") == 0)
            continue;

        if (json_object_object_get_ex(f, "id", &obj))
            file_id = json_object_get_string(obj);

        if (json_object_object_get_ex(f, "url_private_download", &obj))
            url = json_object_get_string(obj);
        if ((!url || !url[0]) &&
            json_object_object_get_ex(f, "url_private", &obj))
            url = json_object_get_string(obj);
        if (!url || !url[0])
        {
            static const char *const thumb_keys[] = {
                "thumb_1024", "thumb_960", "thumb_720", "thumb_480",
                "thumb_360", "thumb_160", "thumb_80", NULL
            };
            int t;

            for (t = 0; thumb_keys[t]; t++)
            {
                if (json_object_object_get_ex(f, thumb_keys[t], &obj))
                {
                    url = json_object_get_string(obj);
                    if (url && url[0])
                        break;
                }
            }
        }
        if (!url || !url[0])
            continue;

        if (json_object_object_get_ex(f, "title", &obj))
            title = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "name", &obj))
            name = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "filetype", &obj))
            filetype = json_object_get_string(obj);
        if (json_object_object_get_ex(f, "mimetype", &obj))
            mimetype = json_object_get_string(obj);

        slack_event_file_preferred_name(preferred, sizeof(preferred),
                                         file_id, name, title, filetype);

        is_image = slack_event_is_image_mime(mimetype) ||
                   slack_event_is_image_filetype(filetype) ||
                   slack_event_is_image_path(preferred[0] ? preferred : url) ||
                   slack_event_is_image_path(name ? name : "");
        is_video = slack_event_is_video_mime(mimetype) ||
                   slack_event_is_video_filetype(filetype) ||
                   slack_event_is_video_path(preferred[0] ? preferred : url) ||
                   slack_event_is_video_path(name ? name : "");
        if (!auto_all && !is_image)
            continue;

        if (is_image && preferred[0] && !slack_event_is_image_path(preferred) &&
            filetype && filetype[0] && !strstr(preferred, filetype))
        {
            char base[256];
            size_t flen = strlen(filetype);
            size_t blen;

            snprintf(base, sizeof(base), "%s", preferred);
            blen = strlen(base);
            if (blen + 1 + flen < sizeof(preferred))
            {
                preferred[blen] = '.';
                memcpy(preferred + blen + 1, filetype, flen);
                preferred[blen + 1 + flen] = '\0';
            }
        }

        /*
         * Only reserve a gate slot when we need a network fetch. Files already
         * on disk are used in phase 2 without counting as in-flight.
         * skip_icat: previews run after print so lines sit under the [file].
         */
        {
            char probe[768];
            struct stat pst;
            int have = 0;

            if (slack_event_download_build_path(probe, sizeof(probe), origin,
                                                 preferred[0] ? preferred : NULL,
                                                 url))
            {
                if (preferred[0])
                {
                    char *sl = strrchr(probe, '/');
                    char name_s[256];

                    if (sl && sl > probe)
                    {
                        size_t dlen = (size_t)(sl - probe);

                        snprintf(name_s, sizeof(name_s), "%s", preferred);
                        slack_event_sanitize_path_component(name_s);
                        if (dlen + 1 + strlen(name_s) + 1 <= sizeof(probe))
                        {
                            probe[dlen] = '\0';
                            snprintf(probe + dlen, sizeof(probe) - dlen,
                                     "/%s", name_s);
                            if (stat(probe, &pst) == 0 && S_ISREG(pst.st_mode) &&
                                pst.st_size > 0)
                                have = 1;
                        }
                    }
                }
                else if (stat(probe, &pst) == 0 && S_ISREG(pst.st_mode) &&
                         pst.st_size > 0)
                    have = 1;
            }
            if (have)
            {
                /*
                 * Video already on disk: make the first-frame thumbnail now
                 * and hold the gate until ffmpeg finishes, so phase 2 can
                 * /icat under the [file] line.
                 */
                if (is_video && slack_event_video_preview_wanted(buffer))
                {
                    gate->remaining++;
                    if (!slack_event_video_thumb_start(buffer, probe, gate, 0))
                        slack_event_hist_gate_done_one(gate);
                }
                n++;
                continue; /* phase 2 will /icat from disk */
            }
        }

        gate->remaining++;
        n++;
        slack_event_download_file_ex(workspace, url, buffer, origin,
                                      preferred[0] ? preferred : NULL,
                                      mimetype, 1, 1 /* skip_icat */, gate);
    }

    if (free_wrap)
        json_object_put(single_wrap);
    return n;
}

/* ============================================================
 * Stars / bookmarks
 * ============================================================ */

static void
slack_event_stars_list_cb(struct t_weeslack_workspace *workspace,
                           int return_code, const char *output,
                           void *user_data)
{
    struct t_gui_buffer *buffer = user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: stars.list failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        return;
    }

    struct json_object *json = slack_json_decode(output);
    if (!json)
        return;

    if (slack_api_check_error(workspace, json, "stars.list"))
    {
        json_object_put(json);
        return;
    }

    struct json_object *items;
    int n = 0;
    if (json_object_object_get_ex(json, "items", &items))
    {
        int count = json_object_array_length(items);
        weechat_printf(buffer, "%sweeslack: %d starred items",
                        weechat_prefix("network"), count);
        for (int i = 0; i < count && i < 40; i++)
        {
            struct json_object *it = json_object_array_get_idx(items, i);
            struct json_object *type_obj, *msg_obj, *ch_obj, *ts_obj, *text_obj;
            struct json_object *user_obj;
            const char *type = "?", *ch = "?", *ts = "?", *text = "", *who = "";
            char ch_disp[128];
            char *fmt = NULL, *emoji = NULL, *ment = NULL;
            struct t_slack_channel *sch = NULL;
            struct t_slack_user *su = NULL;

            if (json_object_object_get_ex(it, "type", &type_obj))
                type = json_object_get_string(type_obj);
            if (json_object_object_get_ex(it, "channel", &ch_obj))
            {
                ch = json_object_get_string(ch_obj);
                sch = ch ? slack_channel_search(ch) : NULL;
                if (sch && sch->name && sch->name[0])
                    ch = sch->name;
            }
            if (json_object_object_get_ex(it, "message", &msg_obj))
            {
                if (json_object_object_get_ex(msg_obj, "ts", &ts_obj))
                    ts = json_object_get_string(ts_obj);
                if (json_object_object_get_ex(msg_obj, "text", &text_obj))
                    text = json_object_get_string(text_obj);
                if (json_object_object_get_ex(msg_obj, "user", &user_obj))
                {
                    const char *uid = json_object_get_string(user_obj);
                    su = uid ? slack_user_search(uid) : NULL;
                    who = su ? slack_user_best_name(su) : (uid ? uid : "");
                }
            }

            snprintf(ch_disp, sizeof(ch_disp), "%s%s",
                     (sch && (sch->type == SLACK_CHANNEL_TYPE_DM ||
                              sch->type == SLACK_CHANNEL_TYPE_MPDM))
                         ? "" : "#",
                     ch ? ch : "?");

            fmt = slack_event_render_formatting(text);
            emoji = slack_event_apply_emoji_mode(workspace, fmt ? fmt : text);
            ment = slack_event_format_mentions(workspace,
                                               emoji ? emoji : text, sch);

            weechat_printf(buffer, "%s  [%s] %s %s%s%s: %.100s%s",
                            weechat_prefix("network"),
                            type ? type : "?",
                            ch_disp,
                            who && who[0] ? who : "",
                            who && who[0] ? " " : "",
                            ts ? ts : "?",
                            ment ? ment : text,
                            (ment && strlen(ment) > 100) ||
                            (!ment && text && strlen(text) > 100) ? "..." : "");
            free(fmt);
            free(emoji);
            free(ment);
            n++;
        }
        if (count > 40)
            weechat_printf(buffer, "%s  … %d more not shown",
                            weechat_prefix("network"), count - 40);
    }
    if (n == 0)
        weechat_printf(buffer, "%sweeslack: no stars (or no access)",
                        weechat_prefix("network"));
    json_object_put(json);
}

void
slack_event_stars_list(struct t_weeslack_workspace *workspace,
                        struct t_gui_buffer *buffer)
{
    if (!workspace)
        return;
    slack_http_request_new(workspace, "stars.list", NULL,
                           slack_event_stars_list_cb, buffer);
}

void
slack_event_star_message(struct t_weeslack_workspace *workspace,
                          const char *channel_id,
                          const char *timestamp,
                          int add)
{
    if (!workspace || !channel_id || !timestamp)
        return;

    struct json_object *params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    json_object_object_add(params, "timestamp",
                           json_object_new_string(timestamp));
    slack_http_request_new(workspace,
                           add ? "stars.add" : "stars.remove",
                           params,
                           slack_event_simple_api_cb,
                           (void *)(add ? "stars.add" : "stars.remove"));
    json_object_put(params);
}

/* ============================================================
 * Join / leave channel
 * ============================================================ */

static void
slack_event_join_cb(struct t_weeslack_workspace *workspace,
                    int return_code, const char *output,
                    void *user_data)
{
    char *name_hint = user_data;
    struct json_object *json, *ch_obj, *id_obj, *name_obj;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: join failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        free(name_hint);
        return;
    }

    json = slack_json_decode(output);
    if (!json)
    {
        free(name_hint);
        return;
    }

    if (slack_api_check_error(workspace, json, "conversations.join"))
    {
        json_object_put(json);
        free(name_hint);
        return;
    }

    if (json_object_object_get_ex(json, "channel", &ch_obj))
    {
        const char *cid = NULL, *cname = NULL;
        enum slack_channel_type ctype = SLACK_CHANNEL_TYPE_CHANNEL;
        struct t_slack_channel *ch;

        if (json_object_object_get_ex(ch_obj, "id", &id_obj))
            cid = json_object_get_string(id_obj);
        if (json_object_object_get_ex(ch_obj, "name", &name_obj))
            cname = json_object_get_string(name_obj);
        if (cid)
        {
            struct json_object *is_priv, *is_im, *is_mpim;
            if (json_object_object_get_ex(ch_obj, "is_im", &is_im) &&
                json_object_get_boolean(is_im))
                ctype = SLACK_CHANNEL_TYPE_DM;
            else if (json_object_object_get_ex(ch_obj, "is_mpim", &is_mpim) &&
                     json_object_get_boolean(is_mpim))
                ctype = SLACK_CHANNEL_TYPE_MPDM;
            else if (json_object_object_get_ex(ch_obj, "is_private", &is_priv) &&
                     json_object_get_boolean(is_priv))
                ctype = SLACK_CHANNEL_TYPE_GROUP;

            ch = slack_channel_search(cid);
            if (!ch)
                ch = slack_channel_new(cid,
                                       cname && cname[0] ? cname : cid,
                                       ctype);
            if (ch)
            {
                slack_channel_set_workspace(ch, workspace);
                slack_channel_update(ch, ch_obj);
                ch->is_member = 1;
                if (!ch->buffer)
                    slack_buffer_new(workspace, ch);
                if (ch->buffer &&
                    weechat_config_boolean(weeslack_config.switch_buffer_on_join))
                    weechat_buffer_set(ch->buffer, "display", "1");
                SLACK_WS_PRINTF(workspace, "%sweeslack: joined #%s",
                                weechat_prefix("network"),
                                ch->name ? ch->name : cid);
            }
        }
    }
    json_object_put(json);
    free(name_hint);
}

void
slack_event_join_channel(struct t_weeslack_workspace *workspace,
                         const char *name_or_id)
{
    struct json_object *params;
    char *hint;
    const char *arg;
    struct t_slack_channel *ch;

    if (!workspace || !name_or_id || !name_or_id[0])
        return;

    arg = name_or_id;
    if (arg[0] == '#')
        arg++;

    /*
     * Already a member with a known model: just reopen the buffer (user
     * closed it earlier) — no API join, no rate-limit hit.
     */
    ch = slack_channel_search(arg);
    if (!ch)
    {
        for (ch = slack_channel_list_global(); ch; ch = ch->next)
        {
            if (ch->workspace && ch->workspace != workspace)
                continue;
            if (ch->name && weechat_strcasecmp(ch->name, arg) == 0)
                break;
        }
    }
    if (ch && ch->is_member)
    {
        if (!ch->buffer)
            slack_buffer_new(workspace, ch);
        if (ch->buffer)
        {
            weechat_buffer_set(ch->buffer, "hidden", "0");
            if (weechat_config_boolean(weeslack_config.switch_buffer_on_join))
                weechat_buffer_set(ch->buffer, "display", "1");
        }
        return;
    }

    hint = strdup(arg);
    params = json_object_new_object();
    /* conversations.join accepts channel id; name works on some tokens */
    json_object_object_add(params, "channel", json_object_new_string(arg));
    slack_http_request_new(workspace, "conversations.join", params,
                           slack_event_join_cb, hint);
    json_object_put(params);
}

static void
slack_event_leave_cb(struct t_weeslack_workspace *workspace,
                     int return_code, const char *output,
                     void *user_data)
{
    char *channel_id = user_data;
    struct json_object *json;
    struct t_slack_channel *ch;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: leave failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        free(channel_id);
        return;
    }

    json = slack_json_decode(output);
    if (json)
    {
        if (!slack_api_check_error(workspace, json, "conversations.leave/close"))
        {
            ch = channel_id ? slack_channel_search(channel_id) : NULL;
            if (ch)
            {
                ch->is_member = 0;
                if (ch->buffer)
                {
                    weechat_printf(ch->buffer,
                                    "%sleft channel%s",
                                    weechat_prefix("network"),
                                    weechat_color("reset"));
                    weechat_buffer_set(ch->buffer, "notify", "none");
                }
            }
            SLACK_WS_PRINTF(workspace, "%sweeslack: left %s",
                            weechat_prefix("network"),
                            ch && ch->name ? ch->name
                                : (channel_id ? channel_id : "?"));
        }
        json_object_put(json);
    }
    free(channel_id);
}

void
slack_event_leave_channel(struct t_weeslack_workspace *workspace,
                          const char *channel_id)
{
    struct json_object *params;
    char *id_copy;
    struct t_slack_channel *ch;
    const char *method = "conversations.leave";

    if (!workspace || !channel_id || !channel_id[0])
        return;

    /* DMs / MPDMs use conversations.close; public/private use leave. */
    ch = slack_channel_search(channel_id);
    if (ch && (ch->type == SLACK_CHANNEL_TYPE_DM ||
               ch->type == SLACK_CHANNEL_TYPE_MPDM))
        method = "conversations.close";

    id_copy = strdup(channel_id);
    params = json_object_new_object();
    json_object_object_add(params, "channel",
                           json_object_new_string(channel_id));
    slack_http_request_new(workspace, method, params,
                           slack_event_leave_cb, id_copy);
    json_object_put(params);
}

struct t_slack_whois_ctx
{
    char *user_id;
    struct t_gui_buffer *buffer;
};

/* defined later — live presence for whois */
static void slack_event_presence_cb(struct t_weeslack_workspace *workspace,
                                    int return_code, const char *output,
                                    void *user_data);

void
slack_event_whois(struct t_weeslack_workspace *workspace,
                  const char *name_or_id,
                  struct t_gui_buffer *buffer)
{
    struct t_slack_user *user;
    struct t_gui_buffer *out;
    const char *presence;

    out = buffer ? buffer : NULL;

    if (!name_or_id || !name_or_id[0])
    {
        weechat_printf(out, "%sweeslack: usage: /cslack whois <user>",
                        weechat_prefix("error"));
        return;
    }

    user = slack_user_search_ws(workspace, name_or_id);
    if (!user)
        user = slack_user_search_name_ws(workspace, name_or_id);
    if (!user)
    {
        /* try @name / display / real (exact, then case-insensitive substring) */
        struct t_slack_user *u;
        const char *q = name_or_id;
        char qlower[128];
        size_t i;

        if (q[0] == '@')
            q++;
        for (i = 0; q[i] && i + 1 < sizeof(qlower); i++)
        {
            char c = q[i];
            if (c >= 'A' && c <= 'Z')
                c = (char)(c - 'A' + 'a');
            qlower[i] = c;
        }
        qlower[i] = '\0';

        for (u = slack_user_list_global(); u; u = u->next)
        {
            if (workspace && u->workspace && u->workspace != workspace)
                continue;
            if ((u->name && weechat_strcasecmp(u->name, q) == 0) ||
                (u->display_name && weechat_strcasecmp(u->display_name, q) == 0) ||
                (u->real_name && weechat_strcasecmp(u->real_name, q) == 0) ||
                (u->id && strcmp(u->id, q) == 0))
            {
                user = u;
                break;
            }
        }
        if (!user && qlower[0])
        {
            for (u = slack_user_list_global(); u; u = u->next)
            {
                const char *fields[3];
                int f;
                fields[0] = u->display_name;
                fields[1] = u->real_name;
                fields[2] = u->name;
                for (f = 0; f < 3; f++)
                {
                    const char *s = fields[f];
                    char slow[160];
                    size_t j;
                    if (!s || !s[0])
                        continue;
                    for (j = 0; s[j] && j + 1 < sizeof(slow); j++)
                    {
                        char c = s[j];
                        if (c >= 'A' && c <= 'Z')
                            c = (char)(c - 'A' + 'a');
                        slow[j] = c;
                    }
                    slow[j] = '\0';
                    if (strstr(slow, qlower) != NULL)
                    {
                        user = u;
                        break;
                    }
                }
                if (user)
                    break;
            }
        }
    }

    if (!user)
    {
        weechat_printf(out, "%sweeslack: user not found: %s",
                        weechat_prefix("error"), name_or_id);
        return;
    }

    presence = user->presence ? user->presence : "unknown";
    weechat_printf(out, "%s[%swhois%s] %s%s%s (%s)",
                    weechat_prefix("network"),
                    weechat_color("bold"), weechat_color("reset"),
                    weechat_color(slack_user_get_color(user)),
                    slack_user_best_name(user),
                    weechat_color("reset"),
                    user->id ? user->id : "?");
    if (user->name && user->name[0])
        weechat_printf(out, "%s  handle: @%s",
                        weechat_prefix("network"), user->name);
    if (user->real_name && user->real_name[0])
        weechat_printf(out, "%s  real name: %s",
                        weechat_prefix("network"), user->real_name);
    if (user->display_name && user->display_name[0])
        weechat_printf(out, "%s  display: %s",
                        weechat_prefix("network"), user->display_name);
    weechat_printf(out, "%s  presence: %s",
                    weechat_prefix("network"), presence);
    if (user->status_text && user->status_text[0])
        weechat_printf(out, "%s  status: %s%s%s",
                        weechat_prefix("network"),
                        user->status_emoji ? user->status_emoji : "",
                        user->status_emoji ? " " : "",
                        user->status_text);
    if (user->is_bot)
        weechat_printf(out, "%s  (bot account)",
                        weechat_prefix("network"));
    if (user->is_external)
        weechat_printf(out, "%s  (external / guest)",
                        weechat_prefix("network"));
    if (user->deleted)
        weechat_printf(out, "%s  (deleted)",
                        weechat_prefix("network"));

    /* live presence via users.getPresence */
    if (workspace && user->id && user->id[0])
    {
        struct t_slack_whois_ctx *ctx = calloc(1, sizeof(*ctx));
        struct json_object *params;

        if (ctx)
        {
            ctx->user_id = strdup(user->id);
            ctx->buffer = out;
            params = json_object_new_object();
            json_object_object_add(params, "user",
                                   json_object_new_string(user->id));
            slack_http_request_new(workspace, "users.getPresence", params,
                                   slack_event_presence_cb, ctx);
            json_object_put(params);
        }
    }
}

/* ============================================================
 * RTM reconnect (fresh rtm.connect URL — no full bootstrap)
 * ============================================================ */

static void
slack_event_rtm_reconnect_cb(struct t_weeslack_workspace *workspace,
                             int return_code, const char *output,
                             void *user_data)
{
    struct json_object *json, *url_obj;

    (void) user_data;

    if (return_code != 0 || !output)
    {
        SLACK_WS_PRINTF(workspace,
                        "%sweeslack: rtm.connect (reconnect) failed (rc=%d)",
                        weechat_prefix("error"), return_code);
        if (workspace && workspace->ws)
            slack_ws_reconnect(workspace->ws);
        return;
    }

    json = slack_json_decode(output);
    if (!json)
    {
        if (workspace && workspace->ws)
            slack_ws_reconnect(workspace->ws);
        return;
    }

    if (slack_api_check_error(workspace, json, "rtm.connect"))
    {
        json_object_put(json);
        if (workspace && workspace->ws)
            slack_ws_reconnect(workspace->ws);
        return;
    }

    if (json_object_object_get_ex(json, "url", &url_obj))
    {
        const char *ws_url = json_object_get_string(url_obj);
        if (!workspace->ws)
            workspace->ws = slack_ws_new(workspace);
        if (workspace->ws && ws_url)
        {
            SLACK_WS_PRINTF(workspace,
                            "%sweeslack: reconnected session — new websocket URL",
                            weechat_prefix("network"));
            slack_ws_connect(workspace->ws, ws_url);
        }
    }

    json_object_put(json);
}

void
slack_event_rtm_reconnect(struct t_weeslack_workspace *workspace)
{
    struct json_object *params;

    if (!workspace || !workspace->token || !workspace->token[0])
        return;

    workspace->connected = 0;
    params = json_object_new_object();
    json_object_object_add(params, "batch_presence_aware",
                           json_object_new_int(1));
    slack_http_request_new(workspace, "rtm.connect", params,
                           slack_event_rtm_reconnect_cb, NULL);
    json_object_put(params);
}

/* ============================================================
 * Directory refresh (users + emoji, no channel re-list)
 * ============================================================ */

static void
slack_event_refresh_users_cb(struct t_weeslack_workspace *workspace,
                             int return_code, const char *output,
                             void *user_data)
{
    (void) user_data;

    /* Reuse users.list parsing by calling the normal users path without
     * continuing bootstrap: parse here lightly then fetch emoji. */
    if (return_code == 0 && output)
    {
        struct json_object *json = slack_json_decode(output);
        if (json && !slack_api_check_error(workspace, json, "users.list"))
        {
            struct json_object *members_obj;
            if (json_object_object_get_ex(json, "members", &members_obj))
            {
                int count = json_object_array_length(members_obj);
                int i;
                for (i = 0; i < count; i++)
                {
                    struct json_object *u_obj =
                        json_object_array_get_idx(members_obj, i);
                    struct json_object *id_obj, *name_obj;
                    const char *uid = NULL, *uname = NULL;
                    if (json_object_object_get_ex(u_obj, "id", &id_obj))
                        uid = json_object_get_string(id_obj);
                    if (json_object_object_get_ex(u_obj, "name", &name_obj))
                        uname = json_object_get_string(name_obj);
                    if (!uid)
                        continue;
                    if (!uname || !uname[0])
                        uname = uid;
                    {
                        struct t_slack_user *user = slack_user_new(uid, uname,
                                                                   workspace);
                        if (user)
                        {
                            slack_user_update(user, u_obj);
                            if (user->is_bot || user->is_app_user)
                            {
                                struct t_slack_bot *bot =
                                    slack_bot_new(uid, uname, workspace);
                                if (bot)
                                    slack_bot_update(bot, u_obj);
                            }
                        }
                    }
                }
            }
            {
                int total = 0;
                struct t_slack_user *u;
                for (u = slack_user_list_global(); u; u = u->next)
                    total++;
                SLACK_WS_PRINTF(workspace, "%sweeslack: refreshed %d users",
                                weechat_prefix("network"), total);
            }
            slack_buffer_purge_hidden_nicks();
        }
        if (json)
            json_object_put(json);
    }
    else
    {
        SLACK_WS_PRINTF(workspace, "%sweeslack: users refresh failed (rc=%d)",
                        weechat_prefix("error"), return_code);
    }

    /* refresh emoji map only (no bootstrap chain) */
    slack_event_fetch_emoji(workspace);
}

void
slack_event_refresh_directory(struct t_weeslack_workspace *workspace)
{
    struct json_object *params;

    if (!workspace)
        return;

    params = json_object_new_object();
    json_object_object_add(params, "limit", json_object_new_int(200));
    slack_http_request_new(workspace, "users.list", params,
                           slack_event_refresh_users_cb, NULL);
    json_object_put(params);
}

/* ============================================================
 * Presence for whois
 * ============================================================ */

static void
slack_event_presence_cb(struct t_weeslack_workspace *workspace,
                        int return_code, const char *output,
                        void *user_data)
{
    struct t_slack_whois_ctx *ctx = user_data;
    struct json_object *json, *pres_obj, *online_obj;
    const char *presence = NULL;
    int online = -1;
    struct t_slack_user *user;

    (void) workspace;

    if (!ctx)
        return;

    if (return_code == 0 && output)
    {
        json = slack_json_decode(output);
        if (json && !slack_api_check_error(workspace, json, "users.getPresence"))
        {
            if (json_object_object_get_ex(json, "presence", &pres_obj))
                presence = json_object_get_string(pres_obj);
            if (json_object_object_get_ex(json, "online", &online_obj))
                online = json_object_get_boolean(online_obj) ? 1 : 0;

            user = ctx->user_id ? slack_user_search(ctx->user_id) : NULL;
            if (user && presence && presence[0])
            {
                free(user->presence);
                user->presence = strdup(presence);
            }

            weechat_printf(ctx->buffer,
                            "%s  presence (live): %s%s%s",
                            weechat_prefix("network"),
                            presence ? presence : "?",
                            online >= 0 ? (online ? " (online)" : " (away)") : "",
                            "");
        }
        if (json)
            json_object_put(json);
    }

    free(ctx->user_id);
    free(ctx);
}
