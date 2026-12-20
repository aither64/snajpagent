/* SPDX-License-Identifier: GPL-2.0-only */
#include "provider_retry.h"
#include "provider.h"

#include <assert.h>
#include <stdio.h>

/* Deliberately file-scope even where used once. Keep these tables here;
 * inlining or removing them requires explicit operator authorization. */
static const char *const transient_codes[] = {"server_error", "internal_server_error",
    "service_unavailable_error", "server_is_overloaded", "rate_limit_exceeded",
    "rate_limit_error", "slow_down"};
static const char *const terminal_codes[] = {"cyber_policy", "content_filter", "insufficient_quota",
    "credit_balance_exhausted", "organization_spend_limit_exceeded",
    "project_spend_limit_exceeded", "organization_usage_limit_exceeded",
    "context_length_exceeded", "max_output_tokens", "invalid_api_key", "permission_denied",
    "unknown_failure"};
static const long retry_statuses[] = {0, 429, 500, 503};

static void
test_http_retry_classes(void)
{
    assert(!snag_provider_http_status_retryable(200));
    assert(!snag_provider_http_status_retryable(400));
    assert(!snag_provider_http_status_retryable(401));
    assert(snag_provider_http_status_retryable(408));
    assert(snag_provider_http_status_retryable(429));
    assert(snag_provider_http_status_retryable(500));
    assert(!snag_provider_http_status_retryable(501));
    assert(snag_provider_http_status_retryable(599));
    assert(!snag_provider_http_status_retryable(600));
}

static void
test_structured_retry_classes(void)
{
    for (size_t s = 0; s < sizeof(retry_statuses) / sizeof(retry_statuses[0]); ++s) {
        for (size_t i = 0; i < sizeof(transient_codes) / sizeof(transient_codes[0]); ++i) {
            assert(snag_provider_failure_retryable(retry_statuses[s], transient_codes[i], NULL));
            assert(snag_provider_failure_retryable(retry_statuses[s], NULL, transient_codes[i]));
            assert(!snag_provider_failure_retryable(
                retry_statuses[s], transient_codes[i], "insufficient_quota"));
            assert(!snag_provider_failure_retryable(
                retry_statuses[s], transient_codes[i], "cyber_policy"));
        }
        for (size_t i = 0; i < sizeof(terminal_codes) / sizeof(terminal_codes[0]); ++i) {
            assert(!snag_provider_failure_retryable(
                retry_statuses[s], terminal_codes[i], "server_error"));
            assert(!snag_provider_failure_retryable(retry_statuses[s], NULL, terminal_codes[i]));
        }
    }
    assert(!snag_provider_failure_retryable(0, "", ""));
    assert(snag_provider_failure_retryable(503, "", ""));
    /* Upstream access-verification failures carried as 503/server_error
     * retry the unchanged request; an actual access denial remains terminal. */
    assert(snag_provider_failure_retryable(503, "upstream_error", "server_error"));
    assert(!snag_provider_failure_retryable(403, "upstream_error", "server_error"));
    assert(!snag_provider_failure_retryable(0, "upstream_error", "server_error"));
    assert(!snag_provider_failure_retryable(503, "upstream_error", "cyber_policy"));
    assert(!snag_provider_failure_retryable(503, "upstream_error", "insufficient_quota"));
    assert(!snag_provider_failure_retryable(400, "server_error", ""));
    assert(!snag_provider_failure_retryable(401, "server_error", ""));
    assert(!snag_provider_failure_retryable(501, "server_error", ""));
}

/* A status, a code and a wrapper type can each suggest a different action. */
static void
test_failure_precedence(void)
{
    static const struct {
        struct snag_provider_failure failure;
        enum snag_failure_kind kind;
        bool transport_retry;
    } cases[] = {
        {{.http_status = 403, .code = "access_denied", .type = "content_filter"},
            SNAG_FAILURE_POLICY, false},
        {{.http_status = 403, .code = "access_denied", .type = "permission_error"},
            SNAG_FAILURE_ACCESS, false},
        {{.http_status = 429, .code = "insufficient_quota", .type = "rate_limit_error"},
            SNAG_FAILURE_OVERLIMIT, false},
        {{.http_status = 429, .code = "context_length_exceeded", .type = "rate_limit_error"},
            SNAG_FAILURE_CONTEXT, false},
        {{.http_status = 503, .code = "upstream_error", .type = "server_error"},
            SNAG_FAILURE_TRANSIENT, true},
        {{.http_status = 503, .code = "server_error"}, SNAG_FAILURE_OVERLOADED, true},
        {{.code = "service_unavailable"}, SNAG_FAILURE_OVERLOADED, false},
        {{.http_status = 429, .code = "unknown", .type = "rate_limit_error"},
            SNAG_FAILURE_OTHER, false},
        {{.http_status = 429}, SNAG_FAILURE_OVERLOADED, true},
        {{.http_status = 503, .type = "proxy_overloaded"}, SNAG_FAILURE_OVERLOADED, false},
        {{.code = "server_is_overloaded", .type = "unknown"}, SNAG_FAILURE_OVERLOADED, false},
        {{.code = "service_unavailable_error"}, SNAG_FAILURE_OVERLOADED, true},
        {{.code = "usage_limit_reached", .type = "vendor.refusal"}, SNAG_FAILURE_POLICY, false},
        {{.message = "service_unavailable"}, SNAG_FAILURE_OTHER, false}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        struct snag_provider_failure_classification result =
            snag_provider_failure_classify(&cases[i].failure);
        assert(result.kind == cases[i].kind);
        assert(result.transport_retry == cases[i].transport_retry);
        assert((result.refusal != NULL) == (result.kind == SNAG_FAILURE_POLICY));
    }
}

static void
test_preflight_routing(void)
{
    const struct snag_provider_failure busy = {.code = "proxy_overloaded"};
    const struct snag_provider_failure quota = {.code = "insufficient_quota"};
    const struct snag_provider_failure denied = {.code = "access_denied"};
    const struct snag_provider_failure policy = {
        .code = "access_denied", .type = "content_filter"};
    assert(snag_provider_prepare_failure(&busy, 429, -1, false) == SNAG_PROVIDER_OVERLOADED);
    assert(snag_provider_prepare_failure(&busy, 429, -1, true) == SNAG_PROVIDER_COMPACT_BUSY);
    assert(snag_provider_prepare_failure(&quota, 429, -1, true) == SNAG_PROVIDER_USAGE_LIMIT);
    assert(snag_provider_prepare_failure(&policy, 403, -1, false) ==
        SNAG_PROVIDER_POLICY_STOP);
    assert(snag_provider_preflight_handled(SNAG_PROVIDER_POLICY_STOP));
    assert(snag_provider_prepare_failure(&denied, 403, -1, false) == -1);
    assert(snag_provider_prepare_failure(&quota, 429, 2, true) == 2);
    assert(!snag_provider_preflight_handled(SNAG_PROVIDER_CONTEXT_OVERFLOW));
    assert(!snag_provider_preflight_handled(SNAG_PROVIDER_COMPACT_BUSY));
    assert(snag_provider_preflight_handled(SNAG_PROVIDER_OVERLOADED));
}

static void
test_retry_after_parser(void)
{
    uint32_t delay = 123u;

    assert(snag_provider_retry_after_parse((const unsigned char *)"0", 1u, &delay) == 0);
    assert(delay == 0u);
    assert(snag_provider_retry_after_parse((const unsigned char *)" 2\t", 3u, &delay) == 0);
    assert(delay == 2000u);
    assert(snag_provider_retry_after_parse((const unsigned char *)"30", 2u, &delay) == 0);
    assert(delay == SNAG_PROVIDER_RETRY_AFTER_MAX_MS);
    assert(snag_provider_retry_after_parse((const unsigned char *)"31", 2u, &delay) < 0);
    assert(snag_provider_retry_after_parse((const unsigned char *)"1.5", 3u, &delay) < 0);
    assert(snag_provider_retry_after_parse(
               (const unsigned char *)"Wed, 21 Oct 2015 07:28:00 GMT", 29u, &delay) < 0);
}

static void
test_retry_delays(void)
{
    assert(snag_provider_retry_delay_ms(0u, false, 0u) == 250u);
    assert(snag_provider_retry_delay_ms(1u, false, 0u) == 500u);
    assert(snag_provider_retry_delay_ms(8u, false, 0u) == 2000u);
    assert(snag_provider_retry_delay_ms(0u, true, 3000u) == 3000u);
    assert(snag_provider_retry_delay_ms(0u, true, SNAG_PROVIDER_RETRY_AFTER_MAX_MS + 1u) == 250u);
}

int
main(void)
{
    test_http_retry_classes();
    test_structured_retry_classes();
    test_failure_precedence();
    test_preflight_routing();
    test_retry_after_parser();
    test_retry_delays();
    puts("test_provider_retry: ok");
    return 0;
}
