#ifndef SLACK_EVENT_H
#define SLACK_EVENT_H

#include <weechat/weechat-plugin.h>
#include <json-c/json.h>
#include "slack_data.h"

struct t_weeslack_workspace;
struct t_slack_channel;

extern void slack_event_handle(struct t_weeslack_workspace *workspace,
                                struct json_object *json);
extern void slack_event_handle_message(struct t_weeslack_workspace *workspace,
                                        struct t_slack_channel *channel,
                                        struct json_object *json,
                                        int history);
extern void slack_event_handle_reaction(struct t_weeslack_workspace *workspace,
                                         struct json_object *json);
/* Enqueue history load (serialised to avoid Slack rate limits).
 * force=1 clears history_state and re-fetches (e.g. /cslack loadhistory). */
/* Suppress auto history/members for a few seconds after mass buffer create */
extern void slack_event_bootstrap_quiet(int seconds);
extern int slack_event_in_bootstrap_quiet(void);
/* Cancel deferred quiet-end history timer (plugin unload). */
extern void slack_event_bootstrap_quiet_cancel(void);
/* Drop pending deferred /icat jobs (plugin unload). */
extern void slack_event_icat_queue_clear(void);
/* After quiet period: enqueue history for open member channels if configured. */
extern void slack_event_schedule_background_history(
    struct t_weeslack_workspace *workspace);

extern void slack_event_fetch_history(struct t_weeslack_workspace *workspace,
                                       struct t_slack_channel *channel);
/*
 * Pull messages newer than cache / last painted ts (slow queue).
 * force=1 ignores focus throttle (reconnect, after /loadhistory dig).
 */
extern void slack_event_fetch_history_catchup(
    struct t_weeslack_workspace *workspace,
    struct t_slack_channel *channel,
    int force);
extern void slack_event_fetch_history_force(struct t_weeslack_workspace *workspace,
                                             struct t_slack_channel *channel);
extern void slack_event_fetch_replies(struct t_weeslack_workspace *workspace,
                                       struct t_slack_channel *thread);
extern void slack_event_fetch_users(struct t_weeslack_workspace *workspace);
extern void slack_event_fetch_bots(struct t_weeslack_workspace *workspace);
extern void slack_event_fetch_emoji(struct t_weeslack_workspace *workspace);
extern void slack_event_fetch_usergroups(struct t_weeslack_workspace *workspace);
/* List members of a usergroup (handle with or without @, or S… id). */
extern void slack_event_usergroup_list_users(struct t_weeslack_workspace *workspace,
                                              const char *handle_or_id,
                                              struct t_gui_buffer *buffer);
extern void slack_event_fetch_channels(struct t_weeslack_workspace *workspace);
/* conversations.info — fill topic/purpose when list omitted them */
extern void slack_event_fetch_channel_info(struct t_weeslack_workspace *workspace,
                                            struct t_slack_channel *channel);
/*
 * Authenticated download →
 *   <root>/weeslack/<origin>/<YYYY-MM-DD>/<file>
 * (Xepher-style; root from look.download_path / $XDG_DOWNLOAD_DIR / ~/Downloads).
 * origin/preferred_name optional (defaults: "misc" / URL basename).
 * Existing files get .1 .2 … suffix.
 */
extern void slack_event_download_file(struct t_weeslack_workspace *workspace,
                                       const char *url,
                                       struct t_gui_buffer *buffer,
                                       const char *origin,
                                       const char *preferred_name);
/* Auto-save message files (live + focus/loadhistory; not background history). */
extern void slack_event_auto_download_message_files(
    struct t_weeslack_workspace *workspace,
    struct t_slack_channel *channel,
    struct json_object *msg_json,
    struct t_gui_buffer *buffer);
extern void slack_event_stars_list(struct t_weeslack_workspace *workspace,
                                    struct t_gui_buffer *buffer);
extern void slack_event_star_message(struct t_weeslack_workspace *workspace,
                                      const char *channel_id,
                                      const char *timestamp,
                                      int add);
extern void slack_event_react(struct t_weeslack_workspace *workspace,
                               const char *channel_id, const char *timestamp,
                               const char *emoji, int add);
extern void slack_event_fetch_members(struct t_weeslack_workspace *workspace,
                                       struct t_slack_channel *channel);
extern void slack_event_mark_read(struct t_weeslack_workspace *workspace,
                                   struct t_slack_channel *channel);
extern void slack_event_set_subscribe(struct t_weeslack_workspace *workspace,
                                       struct t_slack_channel *channel,
                                       int subscribe);
extern void slack_event_send_typing(struct t_weeslack_workspace *workspace,
                                     const char *channel_id);
extern void slack_event_send_message(struct t_weeslack_workspace *workspace,
                                      const char *channel_id,
                                      const char *text,
                                      const char *thread_ts);
extern int slack_api_check_error(struct t_weeslack_workspace *workspace,
                                  struct json_object *json,
                                  const char *context);
extern char *slack_event_replace_emoji(struct t_weeslack_workspace *workspace,
                                        const char *text);
/* Free users/bots/subteams/custom emoji owned by a workspace (unregister). */
extern void slack_event_free_workspace_data(
    struct t_weeslack_workspace *workspace);
/* Load/unload standard emoji map from weemoji.json (WeeChat data dir). */
extern void slack_event_load_weemoji(void);
extern void slack_event_unload_weemoji(void);
extern int slack_event_weemoji_count(void);
extern void slack_event_weemoji_foreach(void (*cb)(const char *name,
                                                   const char *unicode,
                                                   void *data),
                                       void *data);
/* Visit custom emoji names and aliases belonging to this workspace. */
extern void slack_event_custom_emoji_foreach(
    struct t_weeslack_workspace *workspace,
    void (*cb)(const char *name, const char *value, void *data), void *data);
/* Attachment line/preview tags and mouse opening (caller frees the tag). */
extern char *slack_event_file_tag(const char *path);
extern int slack_event_open_file_from_tags(struct t_gui_buffer *buffer,
                                           const char *tags);
extern void slack_event_upload_file(struct t_weeslack_workspace *workspace,
                                     const char *channel_id,
                                     const char *file_path,
                                     const char *thread_ts);
extern char *slack_event_format_mentions(struct t_weeslack_workspace *workspace,
                                          const char *text,
                                          struct t_slack_channel *channel);
extern void slack_event_set_topic(struct t_weeslack_workspace *workspace,
                                   const char *channel_id,
                                   const char *topic);
/* Open DM or MPDM. user_spec is one nick/id or comma-separated list (mpim). */
extern void slack_event_open_dm(struct t_weeslack_workspace *workspace,
                                 const char *user_spec);
extern void slack_event_set_dnd(struct t_weeslack_workspace *workspace,
                                 int enable);
extern void slack_event_set_presence(struct t_weeslack_workspace *workspace,
                                      const char *presence);
/* Slack profile status (emoji + text); empty strings clear fields. */
extern void slack_event_set_profile_status(struct t_weeslack_workspace *workspace,
                                            const char *status_emoji,
                                            const char *status_text);
extern void slack_event_create_channel(struct t_weeslack_workspace *workspace,
                                        const char *name, int is_private);
extern void slack_event_invite_user(struct t_weeslack_workspace *workspace,
                                     const char *channel_id,
                                     const char *user_id_or_name);
/* chat.meMessage — /me style; thread_ts optional. */
extern void slack_event_send_me_message(struct t_weeslack_workspace *workspace,
                                         const char *channel_id,
                                         const char *text,
                                         const char *thread_ts);
/* chat.command — /cslack slash /cmd args */
extern void slack_event_slash_command(struct t_weeslack_workspace *workspace,
                                       const char *channel_id,
                                       const char *command,
                                       const char *text);
/* chat.update / chat.delete — used by s/old/new/ input edits */
extern void slack_event_update_message(struct t_weeslack_workspace *workspace,
                                        const char *channel_id,
                                        const char *timestamp,
                                        const char *text);
extern void slack_event_delete_message(struct t_weeslack_workspace *workspace,
                                        const char *channel_id,
                                        const char *timestamp);
extern void slack_event_set_mute(struct t_weeslack_workspace *workspace,
                                  const char *channel_id, int mute);
extern void slack_event_get_permalink(struct t_weeslack_workspace *workspace,
                                       const char *channel_id,
                                       const char *timestamp,
                                       struct t_gui_buffer *buffer);
extern void slack_event_pin_message(struct t_weeslack_workspace *workspace,
                                     const char *channel_id,
                                     const char *timestamp,
                                     int pin);
extern void slack_event_search_messages(struct t_weeslack_workspace *workspace,
                                         const char *query,
                                         struct t_gui_buffer *buffer);
extern void slack_event_join_channel(struct t_weeslack_workspace *workspace,
                                     const char *name_or_id);
extern void slack_event_leave_channel(struct t_weeslack_workspace *workspace,
                                      const char *channel_id);
extern void slack_event_whois(struct t_weeslack_workspace *workspace,
                              const char *name_or_id,
                              struct t_gui_buffer *buffer);
/* Re-issue rtm.connect for a fresh WebSocket URL (after drop / goodbye). */
extern void slack_event_rtm_reconnect(struct t_weeslack_workspace *workspace);
/* Refresh users.list + emoji.list without full connect bootstrap. */
extern void slack_event_refresh_directory(struct t_weeslack_workspace *workspace);
/* Force re-fetch of channel members into nicklist (clears members_loaded). */
extern void slack_event_refresh_members(struct t_weeslack_workspace *workspace,
                                        struct t_slack_channel *channel);
/* Apply Slack muted_channels preference after connect. */
extern void slack_event_load_mute_prefs(struct t_weeslack_workspace *workspace);
/* Prefs keywords + self nick + member @usergroups → buffer highlight_words */
extern void slack_event_apply_highlight_words(
    struct t_weeslack_workspace *workspace);

#endif
