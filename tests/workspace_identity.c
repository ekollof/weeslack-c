/* Include the entry module to exercise its private token connect path. */
#include <assert.h>
#include <strings.h>
#include "../weeslack.c"

static int buffer_marker;
static struct t_gui_buffer *test_buffer = (struct t_gui_buffer *)&buffer_marker;
static int buffer_closed;
static char last_line[4096];

static const char *buffer_string(struct t_gui_buffer *buffer, const char *key)
{
    assert(buffer == test_buffer && !buffer_closed);
    if (strcmp(key, "plugin") == 0)
        return "weeslack";
    if (strcmp(key, "localvar_slack_workspace_id") == 0)
        return "default";
    return "";
}

static struct t_hdata *hdata_get(struct t_weechat_plugin *plugin, const char *name)
{
    (void)plugin; (void)name;
    return (struct t_hdata *)&buffer_marker;
}

static void *hdata_list(struct t_hdata *hdata, const char *name)
{
    (void)hdata; (void)name;
    return test_buffer;
}

static void *hdata_move(struct t_hdata *hdata, void *ptr, int count)
{
    (void)hdata; (void)ptr; (void)count;
    return NULL;
}

static void buffer_close(struct t_gui_buffer *buffer)
{
    assert(buffer == test_buffer && !buffer_closed);
    buffer_closed = 1;
}

static const char *config_string(struct t_config_option *option)
{
    (void)option;
    return "";
}

static const char *prefix(const char *name)
{
    (void)name;
    return "";
}

static void print_line(struct t_gui_buffer *buffer, time_t date, int usec,
                       const char *tags, const char *format, ...)
{
    va_list args;
    (void)buffer; (void)date; (void)usec; (void)tags;
    assert(!buffer || !buffer_closed);
    va_start(args, format);
    assert(vsnprintf(last_line, sizeof(last_line), format, args) >= 0);
    va_end(args);
}

static char *eval(const char *expr, struct t_hashtable *pointers,
                  struct t_hashtable *vars, struct t_hashtable *options)
{
    (void)expr; (void)pointers; (void)vars; (void)options;
    return strdup("offline-test");
}

static void destroy(struct t_weeslack_workspace *ws)
{
    slack_http_requests_cancel(ws);
    if (ws->prev_workspace)
        ws->prev_workspace->next_workspace = ws->next_workspace;
    else
        weeslack_workspaces = ws->next_workspace;
    if (ws->next_workspace)
        ws->next_workspace->prev_workspace = ws->prev_workspace;
    free(ws->id); free(ws->name); free(ws->token); free(ws->cookie);
    free(ws->my_presence); free(ws);
}

int main(void)
{
    struct t_weechat_plugin api = {0};
    struct t_weeslack_workspace *a, *b, *c;
    api.prefix = prefix;
    api.printf_datetime_tags = print_line;
    api.string_eval_expression = eval;
    api.strcasecmp = strcasecmp;
    api.buffer_get_string = buffer_string;
    api.buffer_close = buffer_close;
    api.hdata_get = hdata_get;
    api.hdata_get_list = hdata_list;
    api.hdata_move = hdata_move;
    api.config_string = config_string;
    weechat_plugin = &api;
    slack_http_set_cooldown(60); /* All connect requests remain offline. */
    a = weeslack_workspace_new("default", "xoxp-team-a", NULL);
    b = weeslack_workspace_new("ws1", "xoxp-team-b", NULL);
    assert(a && b && a != b);
    a->connected = b->connected = 1;
    assert(weeslack_connect_one_token("xoxp-team-b", "default", NULL) == 0);
    assert(strcmp(a->token, "xoxp-team-a") == 0);
    assert(strcmp(b->id, "ws1") == 0 && strcmp(b->token, "xoxp-team-b") == 0);
    destroy(a);
    assert(weeslack_connect_one_token("xoxp-team-b", "default", NULL) == 0);
    assert(strcmp(b->id, "ws1") == 0);
    assert(weeslack_connect_one_token("xoxp-team-c", "ws1", NULL) == 1);
    c = weeslack_workspaces;
    assert(c != b && strcmp(c->id, "ws2") == 0);
    assert(strcmp(b->token, "xoxp-team-b") == 0 && b->connected);
    destroy(c);
    /* A sole workspace must not hijack construction of a new default. */
    c = weeslack_workspace_new("default", "xoxp-team-c", NULL);
    assert(c && c != b && strcmp(c->id, "default") == 0);
    destroy(c); destroy(b);
    assert(!weeslack_workspaces);
    a = weeslack_workspace_new("default", "xoxp-retire", NULL);
    assert(a);
    {
        char *argv[] = {"/cslack", "unregister", "default"};
        assert(weeslack_command_cslack(NULL, NULL, test_buffer, 3, argv, argv)
               == WEECHAT_RC_OK);
        assert(strstr(last_line, "/cslack unregister -yes default"));
    }
    weeslack_workspace_unregister(a, test_buffer);
    assert(buffer_closed && !weeslack_workspaces);
    puts("Workspace: reorder/removal preserves live identities; new IDs avoid collisions");
    return 0;
}
