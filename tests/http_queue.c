/* Offline queue tests: include the implementation to inspect pending jobs. */
#include <assert.h>
#include "../slack_http.c"

struct t_weeslack_config weeslack_config;
static struct t_weechat_plugin api;
struct t_weechat_plugin *weechat_plugin = &api;

void weeslack_record_json_ws(struct t_weeslack_workspace *ws, const char *text)
{
    (void)ws;
    (void)text;
    assert(0 && "offline tests must not record network responses");
}

static char *eval(const char *expr, struct t_hashtable *pointers,
                  struct t_hashtable *vars, struct t_hashtable *options)
{
    (void)expr; (void)pointers; (void)vars; (void)options;
    return strdup("offline-test");
}

static void done(struct t_weeslack_workspace *ws, int rc,
                 const char *body, void *data)
{
    (void)ws; (void)rc; (void)body; (void)data;
    assert(0 && "queued request must not invoke its callback");
}

int main(void)
{
    struct json_object *params = json_object_new_object();
    struct t_slack_http_request *req;
    struct t_slack_curl_xfer slots[SLACK_HTTP_MAX_CONCURRENT] = {{0}};
    api.string_eval_expression = eval;
    assert(params);
    json_object_object_add(params, "code", json_object_new_string("a+b&c"));
    json_object_object_add(params, "redirect_uri",
                           json_object_new_string("https://example.test/oauth"));
    slack_http_set_cooldown(10);
    req = slack_http_request_new(NULL, "oauth.access", params, done, NULL);
    assert(req && !req->in_flight && req->q_linked == 1);
    assert(req->use_post && strstr(req->postfields, "code=a%2bb%26c"));
    assert(strstr(req->postfields, "redirect_uri=https%3a%2f%2fexample.test%2foauth"));
    assert(!slack_http_request_new(NULL, "chat.postMessage", params, done, NULL));
    slack_http_request_free(req);
    g_cooldown_until = 0;
    for (int i = 0; i < SLACK_HTTP_MAX_CONCURRENT - 1; i++)
        slots[i].next = &slots[i + 1];
    g_curl_xfers = slots;
    req = slack_http_request_new(NULL, "oauth.access", params, done, NULL);
    assert(req && !req->in_flight && req->q_linked == 1);
    slack_http_request_free(req);
    g_curl_xfers = NULL;
    assert(slack_http_body_is_ratelimited("{\"ok\":false,\"error\":\"ratelimited\"}"));
    assert(!slack_http_body_is_ratelimited("{\"ok\":true,\"error\":\"ratelimited\"}"));
    assert(!slack_http_body_is_ratelimited("invalid JSON"));
    assert(slack_http_response_is_ratelimited(200,
            "{\"ok\":false,\"error\":\"ratelimited\"}"));
    assert(slack_http_response_is_ratelimited(429, NULL));
    assert(!slack_http_response_is_ratelimited(200,
            "{\"ok\":true,\"text\":\"ratelimited\"}"));
    json_object_put(params);
    assert(!g_fast_head && !slack_http_requests);
    puts("HTTP: OAuth waits for cooldown and full slots; form fields encoded");
    return 0;
}
