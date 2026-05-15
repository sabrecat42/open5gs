/*
 * Copyright (C) 2019-2025 by Sukchan Lee <acetcom@gmail.com>
 *
 * This file is part of Open5GS.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU Affero General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "sbi-path.h"
#include "ngap-path.h"
#include "metrics.h"

#include "ogs-metrics.h"
#include "metrics/prometheus/json_pager.h"
#include "gnb-info.h"
#include "ue-info.h"

#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static ogs_thread_t *thread;
static void amf_main(void *data);
static int initialized = 0;

typedef struct amf_fault_leak_s {
    struct amf_fault_leak_s *next;
    size_t size;
    char data[];
} amf_fault_leak_t;

static struct {
    bool parsed;
    bool enabled;
    bool active_logged;
    int start_after_sec;
    int cpu_burn_max_us;
    size_t leak_bytes_per_event;
    uint64_t event_count;
    size_t leaked_bytes;
    ogs_time_t process_started_at;
    ogs_time_t last_log_at;
    amf_fault_leak_t *leaks;
} amf_fault;

#define AMF_FAULT_RAMP_SECONDS 300
#define AMF_FAULT_LOG_INTERVAL_SECONDS 10

static bool amf_fault_env_enabled(const char *value)
{
    if (!value) return false;

    return !strcasecmp(value, "1") ||
           !strcasecmp(value, "true") ||
           !strcasecmp(value, "yes") ||
           !strcasecmp(value, "on");
}

static int amf_fault_env_int(const char *name, int default_value)
{
    char *value = ogs_env_get(name);
    char *end = NULL;
    long parsed;

    if (!value || !*value)
        return default_value;

    parsed = strtol(value, &end, 10);
    if (!end || *end != '\0' || parsed < 0 || parsed > INT_MAX) {
        ogs_warn("Ignoring invalid %s=%s", name, value);
        return default_value;
    }

    return (int)parsed;
}

static void amf_fault_parse_config(void)
{
    if (amf_fault.parsed)
        return;

    memset(&amf_fault, 0, sizeof(amf_fault));
    amf_fault.parsed = true;
    amf_fault.process_started_at = ogs_get_monotonic_time();
    amf_fault.enabled = amf_fault_env_enabled(
            ogs_env_get("AMF_FAULT_ENABLED"));

    if (!amf_fault.enabled)
        return;

    amf_fault.start_after_sec =
        amf_fault_env_int("AMF_FAULT_START_AFTER_SEC", 0);
    amf_fault.cpu_burn_max_us =
        amf_fault_env_int("AMF_FAULT_CPU_BURN_MAX_US", 50000);
    amf_fault.leak_bytes_per_event =
        (size_t)amf_fault_env_int(
                "AMF_FAULT_LEAK_BYTES_PER_EVENT", 65536);

    ogs_warn("AMF fault enabled: start_after_sec[%d] "
            "cpu_burn_max_us[%d] leak_bytes_per_event[%zu] "
            "ramp_seconds[%d]",
            amf_fault.start_after_sec, amf_fault.cpu_burn_max_us,
            amf_fault.leak_bytes_per_event, AMF_FAULT_RAMP_SECONDS);
}

static void amf_fault_leak_memory(size_t bytes)
{
    amf_fault_leak_t *leak = NULL;

    if (!bytes)
        return;

    leak = malloc(sizeof(*leak) + bytes);
    if (!leak) {
        ogs_error("AMF fault memory allocation failed [%zu]", bytes);
        return;
    }

    leak->size = bytes;
    memset(leak->data, 0xa5, bytes);
    leak->next = amf_fault.leaks;
    amf_fault.leaks = leak;
    amf_fault.leaked_bytes += bytes;
}

static void amf_fault_burn_cpu(int burn_us)
{
    volatile uint64_t spin = 0;
    ogs_time_t end;

    if (burn_us <= 0)
        return;

    end = ogs_get_monotonic_time() + burn_us;
    while (ogs_get_monotonic_time() < end)
        spin++;
}

static void amf_fault_apply(void)
{
    ogs_time_t now;
    int elapsed_sec;
    int active_sec;
    int burn_us;

    amf_fault_parse_config();
    if (!amf_fault.enabled)
        return;

    now = ogs_get_monotonic_time();
    elapsed_sec = (int)((now - amf_fault.process_started_at) /
            OGS_USEC_PER_SEC);
    if (elapsed_sec < amf_fault.start_after_sec)
        return;

    active_sec = elapsed_sec - amf_fault.start_after_sec;
    burn_us = amf_fault.cpu_burn_max_us;
    if (active_sec < AMF_FAULT_RAMP_SECONDS)
        burn_us = (burn_us * active_sec) / AMF_FAULT_RAMP_SECONDS;

    if (!amf_fault.active_logged) {
        ogs_warn("AMF fault activated after [%d] seconds", elapsed_sec);
        amf_fault.active_logged = true;
    }

    amf_fault.event_count++;
    amf_fault_leak_memory(amf_fault.leak_bytes_per_event);
    amf_fault_burn_cpu(burn_us);

    if (!amf_fault.last_log_at ||
        now - amf_fault.last_log_at >=
            ogs_time_from_sec(AMF_FAULT_LOG_INTERVAL_SECONDS)) {
        ogs_warn("AMF fault status: active_sec[%d] event_count[%" PRIu64 "] "
                "cpu_burn_us[%d] leaked_bytes[%zu]",
                active_sec, amf_fault.event_count,
                burn_us, amf_fault.leaked_bytes);
        amf_fault.last_log_at = now;
    }
}

int amf_initialize(void)
{
    int rv;

#define APP_NAME "amf"
    rv = ogs_app_parse_local_conf(APP_NAME);
    if (rv != OGS_OK) return rv;

    amf_metrics_init();

    ogs_sbi_context_init(OpenAPI_nf_type_AMF);
    amf_context_init();

    rv = ogs_log_config_domain(
            ogs_app()->logger.domain, ogs_app()->logger.level);
    if (rv != OGS_OK) return rv;

    amf_fault_parse_config();

    rv = ogs_sbi_context_parse_config(APP_NAME, "nrf", "scp");
    if (rv != OGS_OK) return rv;

    rv = ogs_metrics_context_parse_config(APP_NAME);
    if (rv != OGS_OK) return rv;

    rv = amf_context_parse_config();
    if (rv != OGS_OK) return rv;

    rv = amf_context_nf_info();
    if (rv != OGS_OK) return rv;

    ogs_metrics_context_open(ogs_metrics_self());

    /* dumpers /gnb-info /ue-info */
    ogs_metrics_register_custom_ep(amf_dump_gnb_info, "/gnb-info");
    ogs_metrics_register_custom_ep(amf_dump_ue_info, "/ue-info");

    rv = amf_sbi_open();
    if (rv != OGS_OK) return rv;

    rv = ngap_open();
    if (rv != OGS_OK) return rv;

    thread = ogs_thread_create(amf_main, NULL);
    if (!thread) return OGS_ERROR;

    initialized = 1;

    return OGS_OK;
}

static ogs_timer_t *t_termination_holding = NULL;

static void event_termination(void)
{
    ogs_sbi_nf_instance_t *nf_instance = NULL;

    /* Sending NF Instance De-registration to NRF */
    ogs_list_for_each(&ogs_sbi_self()->nf_instance_list, nf_instance)
        ogs_sbi_nf_fsm_fini(nf_instance);

    /* Gracefully shutdown the server by sending GOAWAY to each session. */
    ogs_sbi_server_graceful_shutdown_all();

    /* Starting holding timer */
    t_termination_holding = ogs_timer_add(ogs_app()->timer_mgr, NULL, NULL);
    ogs_assert(t_termination_holding);
#define TERMINATION_HOLDING_TIME ogs_time_from_msec(300)
    ogs_timer_start(t_termination_holding, TERMINATION_HOLDING_TIME);

    /* Sending termination event to the queue */
    ogs_queue_term(ogs_app()->queue);
    ogs_pollset_notify(ogs_app()->pollset);
}

void amf_terminate(void)
{
    if (!initialized) return;

    /* Daemon terminating */
    event_termination();
    ogs_thread_destroy(thread);
    ogs_timer_delete(t_termination_holding);

    ngap_close();
    amf_sbi_close();

    ogs_metrics_context_close(ogs_metrics_self());

    amf_context_final();
    ogs_sbi_context_final();

    amf_metrics_final();
}

static void amf_main(void *data)
{
    ogs_fsm_t amf_sm;
    int rv;

    ogs_fsm_init(&amf_sm, amf_state_initial, amf_state_final, 0);

    for ( ;; ) {
        ogs_pollset_poll(ogs_app()->pollset,
                ogs_timer_mgr_next(ogs_app()->timer_mgr));

        /*
         * After ogs_pollset_poll(), ogs_timer_mgr_expire() must be called.
         *
         * The reason is why ogs_timer_mgr_next() can get the current value
         * when ogs_timer_stop() is called internally in ogs_timer_mgr_expire().
         *
         * You should not use event-queue before ogs_timer_mgr_expire().
         * In this case, ogs_timer_mgr_expire() does not work
         * because 'if rv == OGS_DONE' statement is exiting and
         * not calling ogs_timer_mgr_expire().
         */
        ogs_timer_mgr_expire(ogs_app()->timer_mgr);

        for ( ;; ) {
            amf_event_t *e = NULL;

            rv = ogs_queue_trypop(ogs_app()->queue, (void**)&e);
            ogs_assert(rv != OGS_ERROR);

            if (rv == OGS_DONE)
                goto done;

            if (rv == OGS_RETRY)
                break;

            ogs_assert(e);
            amf_fault_apply();
            ogs_fsm_dispatch(&amf_sm, e);
            ogs_event_free(e);
        }
    }
done:

    ogs_fsm_fini(&amf_sm, 0);
}
