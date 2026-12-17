#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "axon/repository.h"
#include "axon/color.h"
#include <curl/curl.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define IP_FAMILY_CACHE_SIZE 128
#define SLOW_DOWNLOAD_WINDOW_MS 1500
#define SLOW_DOWNLOAD_THRESHOLD_BPS (128 * 1024)
#define FAMILY_SWITCH_COOLDOWN_MS 5000

typedef struct {
    char *host;
    bool has_ipv4;
    bool has_ipv6;
    long preference;
    int64_t rate_v4;
    int64_t rate_v6;
    int64_t best_rate;
    int64_t last_switch_ms;
} ip_family_cache_entry_t;

static ip_family_cache_entry_t ip_family_cache[IP_FAMILY_CACHE_SIZE];

static void url_hostname(const char *url, char *out, size_t out_len) {
    out[0] = '\0';
    if (!url) return;
    const char *scheme = strstr(url, "://");
    const char *host = scheme ? scheme + 3 : url;
    const char *authority_end = strchr(host, '/');
    const char *at = strchr(host, '@');
    if (at && (!authority_end || at < authority_end)) host = at + 1;
    size_t len = authority_end ? (size_t)(authority_end - host) : strlen(host);
    if (len > 0 && host[0] == '[') {
        const char *close = memchr(host, ']', len);
        if (close) {
            size_t inner = (size_t)(close - host - 1);
            if (inner >= out_len) inner = out_len - 1;
            memcpy(out, host + 1, inner);
            out[inner] = '\0';
            return;
        }
    }
    const char *colon = memchr(host, ':', len);
    if (colon) len = (size_t)(colon - host);
    if (len >= out_len) len = out_len - 1;
    memcpy(out, host, len);
    out[len] = '\0';
}

static bool host_has_family(const char *host, int family) {
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *result = NULL;
    bool found = getaddrinfo(host, NULL, &hints, &result) == 0 && result != NULL;
    if (result) freeaddrinfo(result);
    return found;
}

static ip_family_cache_entry_t *ip_family_cache_for_host(const char *host) {
    if (!host || !*host) return NULL;
    for (size_t i = 0; i < IP_FAMILY_CACHE_SIZE; i++) {
        if (ip_family_cache[i].host && strcmp(ip_family_cache[i].host, host) == 0)
            return &ip_family_cache[i];
        if (!ip_family_cache[i].host) {
            ip_family_cache[i].host = strdup(host);
            if (!ip_family_cache[i].host) return NULL;
            ip_family_cache[i].has_ipv4 = host_has_family(host, AF_INET);
            ip_family_cache[i].has_ipv6 = host_has_family(host, AF_INET6);
            ip_family_cache[i].preference = CURL_IPRESOLVE_WHATEVER;
            ip_family_cache[i].rate_v4 = 0;
            ip_family_cache[i].rate_v6 = 0;
            ip_family_cache[i].best_rate = 0;
            ip_family_cache[i].last_switch_ms = 0;
            return &ip_family_cache[i];
        }
    }
    return NULL;
}

/* Start with libcurl's normal Happy Eyeballs resolution; if a host turns out
 * to be slow on the chosen family, downloads switch to the other family and
 * remember the faster choice for the rest of the process. */
static long preferred_ipresolve(const char *url) {
    char host[256];
    url_hostname(url, host, sizeof(host));
    ip_family_cache_entry_t *entry = ip_family_cache_for_host(host);
    return entry ? entry->preference : CURL_IPRESOLVE_WHATEVER;
}

static void host_record_rate(const char *url, bool is_ipv6, int64_t bps) {
    char host[256];
    url_hostname(url, host, sizeof(host));
    ip_family_cache_entry_t *entry = ip_family_cache_for_host(host);
    if (!entry) return;
    int64_t *rate = is_ipv6 ? &entry->rate_v6 : &entry->rate_v4;
    if (bps > *rate) *rate = bps;
    if (bps > entry->best_rate) entry->best_rate = bps;
}

static bool host_transfer_is_slow(const char *url, int64_t bps) {
    if (bps < SLOW_DOWNLOAD_THRESHOLD_BPS) return true;
    char host[256];
    url_hostname(url, host, sizeof(host));
    ip_family_cache_entry_t *entry = ip_family_cache_for_host(host);
    if (!entry || entry->best_rate < 512 * 1024) return false;
    return bps * 8 < entry->best_rate;
}

static bool host_switch_family(const char *url, bool current_is_ipv6, int64_t bps,
                               int64_t now_ms, long *target) {
    char host[256];
    url_hostname(url, host, sizeof(host));
    ip_family_cache_entry_t *entry = ip_family_cache_for_host(host);
    if (!entry) return false;

    if (current_is_ipv6) {
        if (!entry->has_ipv4) return false;
    } else if (!entry->has_ipv6) {
        return false;
    }
    long target_pref = current_is_ipv6 ? CURL_IPRESOLVE_V4 : CURL_IPRESOLVE_V6;
    if (entry->preference == target_pref) {
        *target = target_pref;
        return true;
    }
    if (entry->last_switch_ms > 0 &&
        now_ms - entry->last_switch_ms < FAMILY_SWITCH_COOLDOWN_MS) {
        return false;
    }
    int64_t other_rate = current_is_ipv6 ? entry->rate_v4 : entry->rate_v6;
    if (other_rate > 0 && other_rate < bps * 2) return false;
    *target = target_pref;
    return true;
}

static void host_set_family_preference(const char *url, long preference, int64_t switch_time_ms) {
    char host[256];
    url_hostname(url, host, sizeof(host));
    ip_family_cache_entry_t *entry = ip_family_cache_for_host(host);
    if (!entry) return;
    entry->preference = preference;
    entry->last_switch_ms = switch_time_ms;
}

/* If forcing IPv4 fails before any data arrives (for example on an
 * IPv6-only network that still has a stale/host A record), retry the same
 * URL with the normal dual-stack resolver instead of failing outright. */
static bool address_family_fallback_retryable(CURLcode result, long http_code) {
    if (http_code != 0) return false;
    switch (result) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_OPERATION_TIMEDOUT:
        return true;
    default:
        return false;
    }
}

int axon_mkdir_p(const char *path, mode_t mode) {
    if (!path || !*path) return -1;

    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len > 0 && tmp[len - 1] == '/') {
        tmp[len - 1] = '\0';
    }

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                return -1;
            }
            *p = '/';
        }
    }

    if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
        return -1;
    }

    return 0;
}

typedef struct {
    const char *display_name;
    bool color;
    curl_off_t last_dlnow;
} download_progress_ctx_t;

static void format_size(curl_off_t bytes, char *out, size_t out_len) {
    if (bytes >= 1024 * 1024 * 1024) {
        snprintf(out, out_len, "%.2f GiB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024 * 1024) {
        snprintf(out, out_len, "%.2f MiB", (double)bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024) {
        snprintf(out, out_len, "%.1f KiB", (double)bytes / 1024.0);
    } else {
        snprintf(out, out_len, "%lld B", (long long)bytes);
    }
}

static int xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ultotal;
    (void)ulnow;
    download_progress_ctx_t *ctx = (download_progress_ctx_t *)clientp;
    if (!ctx) return 0;

    const char *name = ctx->display_name ? ctx->display_name : "download";
    char now_str[32], tot_str[32];
    format_size(dlnow, now_str, sizeof(now_str));

    if (dltotal > 0) {
        format_size(dltotal, tot_str, sizeof(tot_str));
        int percent = (int)((dlnow * 100) / dltotal);
        if (percent > 100) percent = 100;

        int bar_width = 24;
        int filled = (percent * bar_width) / 100;
        char bar[32];
        for (int i = 0; i < bar_width; i++) {
            bar[i] = (i < filled) ? '#' : '-';
        }
        bar[bar_width] = '\0';

        if (ctx->color) {
            printf("\r  %s%-16s%s %s%8s%s / %-8s %s[%s]%s %s%3d%%%s\033[K",
                   ANSI_BOLD_CYAN, name, ANSI_RESET,
                   ANSI_BOLD_YELLOW, now_str, ANSI_RESET,
                   tot_str,
                   ANSI_BOLD_GREEN, bar, ANSI_RESET,
                   ANSI_BOLD_WHITE, percent, ANSI_RESET);
        } else {
            printf("\r  %-16s %8s / %-8s [%s] %3d%%\033[K",
                   name, now_str, tot_str, bar, percent);
        }
    } else if (dlnow > 0) {
        if (ctx->color) {
            printf("\r  %s%-16s%s %s%8s%s downloaded",
                   ANSI_BOLD_CYAN, name, ANSI_RESET,
                   ANSI_BOLD_YELLOW, now_str, ANSI_RESET);
        } else {
            printf("\r  %-16s %8s downloaded", name, now_str);
        }
    }

    fflush(stdout);
    return 0;
}

static size_t write_file_cb(void *ptr, size_t size, size_t nmemb, void *stream) {
    return fwrite(ptr, size, nmemb, (FILE *)stream);
}

int axon_download_file(const char *url, const char *dest_path, const char *display_name, bool show_progress, bool color) {
    if (!url || !dest_path) return -1;

    char part_path[2048];
    int part_path_len = snprintf(part_path, sizeof(part_path), "%s.part.XXXXXX", dest_path);
    if (part_path_len < 0 || (size_t)part_path_len >= sizeof(part_path)) {
        errno = ENAMETOOLONG;
        if (color) {
            fprintf(stderr, "  %serror:%s temporary download path is too long\n",
                    ANSI_BOLD_RED, ANSI_RESET);
        } else {
            fprintf(stderr, "  error: temporary download path is too long\n");
        }
        return -2;
    }

    int part_fd = mkstemp(part_path);
    if (part_fd < 0) {
        if (color) {
            fprintf(stderr, "  %serror:%s failed to create '%s%s%s': %s\n",
                    ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, part_path, ANSI_RESET, strerror(errno));
        } else {
            fprintf(stderr, "  error: failed to create '%s': %s\n", part_path, strerror(errno));
        }
        return -2;
    }

    FILE *fp = fdopen(part_fd, "wb");
    if (!fp) {
        int saved_errno = errno;
        close(part_fd);
        remove(part_path);
        errno = saved_errno;
        if (color) {
            fprintf(stderr, "  %serror:%s failed to open temporary download '%s%s%s': %s\n",
                    ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, part_path, ANSI_RESET, strerror(errno));
        } else {
            fprintf(stderr, "  error: failed to open temporary download '%s': %s\n",
                    part_path, strerror(errno));
        }
        return -2;
    }

    CURL *curl = curl_easy_init();
    if (!curl) {
        fclose(fp);
        remove(part_path);
        return -1;
    }

    download_progress_ctx_t prog_ctx = {
        .display_name = display_name,
        .color = color,
        .last_dlnow = 0
    };

    long ipresolve = preferred_ipresolve(url);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, ipresolve);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_file_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Axon/1.0 (AvoryOS)");
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 15L);

    if (show_progress) {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, xferinfo_cb);
        curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &prog_ctx);
    } else {
        curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 1L);
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    if (res != CURLE_OK && ipresolve != CURL_IPRESOLVE_WHATEVER &&
        address_family_fallback_retryable(res, http_code) &&
        !ferror(fp) && fflush(fp) == 0 &&
        ftruncate(fileno(fp), 0) == 0 && fseek(fp, 0, SEEK_SET) == 0) {
        clearerr(fp);
        host_set_family_preference(url, CURL_IPRESOLVE_WHATEVER, 0);
        curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_WHATEVER);
        res = curl_easy_perform(curl);
        http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    }

    fclose(fp);
    curl_easy_cleanup(curl);

    if (show_progress && res == CURLE_OK) {
        printf("\n");
    }

    if (res != CURLE_OK || (http_code != 0 && (http_code < 200 || http_code >= 300))) {
        remove(part_path);
        return -1;
    }

    /* Atomically publish the uniquely named temporary download. */
    if (rename(part_path, dest_path) != 0) {
        if (color) {
            fprintf(stderr, "  %serror:%s failed to finalize '%s%s%s': %s\n",
                    ANSI_BOLD_RED, ANSI_RESET, ANSI_BOLD_WHITE, dest_path, ANSI_RESET, strerror(errno));
        } else {
            fprintf(stderr, "  error: failed to finalize '%s': %s\n", dest_path, strerror(errno));
        }
        remove(part_path);
        return -2;
    }

    return 0;
}

static int parallel_xferinfo_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)ultotal;
    (void)ulnow;
    axon_download_task_t *task = (axon_download_task_t *)clientp;
    if (!task) return 0;
    task->dlnow = task->resume_from + (int64_t)dlnow;
    if (dltotal > 0) {
        task->dltotal = task->resume_from + (int64_t)dltotal;
    }
    return 0;
}

static int64_t get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool retryable_transfer(CURLcode result, long http_code) {
    switch (result) {
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT:
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_OPERATION_TIMEDOUT:
    case CURLE_PARTIAL_FILE:
    case CURLE_GOT_NOTHING:
    case CURLE_SEND_ERROR:
    case CURLE_RECV_ERROR:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
        return true;
    case CURLE_HTTP_RETURNED_ERROR:
        return http_code == 408 || http_code == 500 || http_code == 502 ||
               http_code == 503 || http_code == 504;
    default:
        return false;
    }
}

static int start_download_task(CURLM *multi, axon_download_task_t *task, bool is_tty, bool color) {
    if (!task || task->current_url_idx >= task->url_count) {
        if (task) task->status = -1;
        return -1;
    }

    char part_path[2048];
    FILE *fp;
    if (task->resume_from > 0) {
        memcpy(part_path, task->part_path, sizeof(part_path));
        fp = fopen(part_path, "ab");
        if (!fp) {
            snprintf(task->error, sizeof(task->error), "reopening temporary file: %s", strerror(errno));
            unlink(part_path);
            task->status = -1;
            return -1;
        }
    } else {
        int part_path_len = snprintf(part_path, sizeof(part_path), "%s.part.XXXXXX", task->dest_path);
        if (part_path_len < 0 || (size_t)part_path_len >= sizeof(part_path)) {
            snprintf(task->error, sizeof(task->error), "temporary file path is too long");
            task->status = -1;
            return -1;
        }

        int part_fd = mkstemp(part_path);
        if (part_fd < 0) {
            snprintf(task->error, sizeof(task->error), "creating temporary file: %s", strerror(errno));
            task->status = -1;
            return -1;
        }

        fp = fdopen(part_fd, "wb");
        if (!fp) {
            snprintf(task->error, sizeof(task->error), "opening temporary file: %s", strerror(errno));
            close(part_fd);
            unlink(part_path);
            task->status = -1;
            return -1;
        }

    }

    CURL *easy = curl_easy_init();
    if (!easy) {
        snprintf(task->error, sizeof(task->error), "could not initialize curl");
        fclose(fp);
        unlink(part_path);
        task->status = -1;
        return -1;
    }

    strncpy(task->part_path, part_path, sizeof(task->part_path) - 1);
    task->part_path[sizeof(task->part_path) - 1] = '\0';
    task->fp = fp;
    task->easy = easy;
    task->dlnow = task->resume_from;
    task->dltotal = (int64_t)task->expected_size;
    task->sample_ms = get_time_ms();
    task->sample_bytes = task->dlnow;

    const char *url = task->urls[task->current_url_idx];
    long ipresolve = task->forced_ipresolve;
    if (ipresolve == CURL_IPRESOLVE_WHATEVER)
        ipresolve = preferred_ipresolve(url);
    if (task->ip_fallback)
        ipresolve = CURL_IPRESOLVE_WHATEVER;
    task->active_ipresolve = ipresolve;
    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_IPRESOLVE, ipresolve);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_file_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "Axon/1.0 (AvoryOS)");
    curl_easy_setopt(easy, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, task->retry_package ? 30L : 15L);
    if (task->resume_from > 0)
        curl_easy_setopt(easy, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)task->resume_from);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, parallel_xferinfo_cb);
    curl_easy_setopt(easy, CURLOPT_XFERINFODATA, task);
    curl_easy_setopt(easy, CURLOPT_PRIVATE, task);

    CURLMcode mrc = curl_multi_add_handle(multi, easy);
    if (mrc != CURLM_OK) {
        snprintf(task->error, sizeof(task->error), "%s", curl_multi_strerror(mrc));
        fclose(fp);
        task->fp = NULL;
        unlink(task->part_path);
        curl_easy_cleanup(easy);
        task->easy = NULL;
        task->status = -1;
        return -1;
    }

    task->status = 2; /* active */
    if (!is_tty) {
        if (task->reconnect_attempts > 0 && task->recovery_attempts > 0 &&
            task->current_url_idx == 0 && task->attempts == 0) {
            if (color) {
                printf("  %s::%s Retrying %s%s%s on a fresh connection...\n",
                       ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, task->display_name ? task->display_name : "package", ANSI_RESET);
            } else {
                printf("  :: Retrying %s on a fresh connection...\n", task->display_name ? task->display_name : "package");
            }
        } else if ((task->ip_fallback || task->family_switched) &&
                   task->current_url_idx == 0 && task->attempts == 0) {
            if (color) {
                printf("  %s::%s Retrying %s%s%s using alternate address family...\n",
                       ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, task->display_name ? task->display_name : "package", ANSI_RESET);
            } else {
                printf("  :: Retrying %s using alternate address family...\n", task->display_name ? task->display_name : "package");
            }
        } else if (task->current_url_idx == 0 && task->attempts == 0) {
            if (color) {
                printf("  %s::%s Downloading %s%s%s...\n",
                       ANSI_BOLD_BLUE, ANSI_RESET, ANSI_BOLD_WHITE, task->display_name ? task->display_name : "package", ANSI_RESET);
            } else {
                printf("  :: Downloading %s...\n", task->display_name ? task->display_name : "package");
            }
        } else {
            if (color) {
                printf("  %s::%s Retrying %s%s%s on mirror %zu...\n",
                       ANSI_BOLD_YELLOW, ANSI_RESET, ANSI_BOLD_WHITE, task->display_name ? task->display_name : "package", ANSI_RESET, task->current_url_idx + 1);
            } else {
                printf("  :: Retrying %s on mirror %zu...\n", task->display_name ? task->display_name : "package", task->current_url_idx + 1);
            }
        }
        fflush(stdout);
    }
    return 0;
}

static void render_slots(axon_download_task_t **slots, int num_slots, int *lines_rendered, bool color, size_t task_count) {
    if (task_count == 1) {
        axon_download_task_t *t = slots[0];
        if (!t) return;
        const char *name = t->display_name ? t->display_name : "download";
        char now_str[32], tot_str[32];
        format_size((curl_off_t)t->dlnow, now_str, sizeof(now_str));
        if (t->dltotal > 0) {
            format_size((curl_off_t)t->dltotal, tot_str, sizeof(tot_str));
            int percent = (int)((t->dlnow * 100) / t->dltotal);
            if (percent > 100) percent = 100;
            int bar_width = 20;
            int filled = (percent * bar_width) / 100;
            char bar[32];
            for (int b = 0; b < bar_width; b++) bar[b] = (b < filled) ? '#' : '-';
            bar[bar_width] = '\0';
            if (color) {
                printf("\r  %s%-24.24s%s %s%8s%s / %-8s %s[%s]%s %s%3d%%%s\033[K",
                       ANSI_BOLD_CYAN, name, ANSI_RESET,
                       ANSI_BOLD_YELLOW, now_str, ANSI_RESET,
                       tot_str,
                       ANSI_BOLD_GREEN, bar, ANSI_RESET,
                       ANSI_BOLD_WHITE, percent, ANSI_RESET);
            } else {
                printf("\r  %-24.24s %8s / %-8s [%s] %3d%%\033[K",
                       name, now_str, tot_str, bar, percent);
            }
        } else if (t->dlnow > 0) {
            if (color) {
                printf("\r  %s%-24.24s%s %s%8s%s downloaded\033[K",
                       ANSI_BOLD_CYAN, name, ANSI_RESET,
                       ANSI_BOLD_YELLOW, now_str, ANSI_RESET);
            } else {
                printf("\r  %-24.24s %8s downloaded\033[K", name, now_str);
            }
        }
        fflush(stdout);
        *lines_rendered = 1;
        return;
    }

    if (*lines_rendered > 0) {
        printf("\033[%dA\r", *lines_rendered);
    }

    for (int s = 0; s < num_slots; s++) {
        axon_download_task_t *t = slots[s];
        if (t) {
            const char *name = t->display_name ? t->display_name : "download";
            char now_str[32], tot_str[32];
            format_size((curl_off_t)t->dlnow, now_str, sizeof(now_str));
            if (t->dltotal > 0) {
                format_size((curl_off_t)t->dltotal, tot_str, sizeof(tot_str));
                int percent = (int)((t->dlnow * 100) / t->dltotal);
                if (percent > 100) percent = 100;
                int bar_width = 18;
                int filled = (percent * bar_width) / 100;
                char bar[32];
                for (int b = 0; b < bar_width; b++) bar[b] = (b < filled) ? '#' : '-';
                bar[bar_width] = '\0';
                if (color) {
                    printf("  %s%-24.24s%s %s%8s%s / %-8s %s[%s]%s %s%3d%%%s\033[K\n",
                           ANSI_BOLD_CYAN, name, ANSI_RESET,
                           ANSI_BOLD_YELLOW, now_str, ANSI_RESET,
                           tot_str,
                           ANSI_BOLD_GREEN, bar, ANSI_RESET,
                           ANSI_BOLD_WHITE, percent, ANSI_RESET);
                } else {
                    printf("  %-24.24s %8s / %-8s [%s] %3d%%\033[K\n",
                           name, now_str, tot_str, bar, percent);
                }
            } else {
                if (color) {
                    printf("  %s%-24.24s%s %s%8s%s downloaded\033[K\n",
                           ANSI_BOLD_CYAN, name, ANSI_RESET,
                           ANSI_BOLD_YELLOW, now_str, ANSI_RESET);
                } else {
                    printf("  %-24.24s %8s downloaded\033[K\n", name, now_str);
                }
            }
        } else {
            printf("\033[K\n");
        }
    }
    fflush(stdout);
    *lines_rendered = num_slots;
}

int axon_download_parallel(axon_download_task_t *tasks, size_t task_count, int max_concurrent, bool color) {
    if (!tasks || task_count == 0) return 0;
    if (max_concurrent < 1) max_concurrent = 1;
    if (max_concurrent > (int)task_count) max_concurrent = (int)task_count;
    if (max_concurrent > 32) max_concurrent = 32;

    bool is_tty = isatty(STDOUT_FILENO);

    for (size_t i = 0; i < task_count; i++) {
        tasks[i].status = 1; /* pending */
        tasks[i].retryable = false;
        tasks[i].attempts = 0;
        tasks[i].resume_from = 0;
        tasks[i].ip_fallback = false;
        tasks[i].family_switched = false;
        tasks[i].active_ipresolve = CURL_IPRESOLVE_WHATEVER;
        tasks[i].forced_ipresolve = CURL_IPRESOLVE_WHATEVER;
        tasks[i].reconnect_attempts = 0;
        tasks[i].recovery_attempts = 0;
        tasks[i].sample_ms = 0;
        tasks[i].sample_bytes = 0;
        tasks[i].error[0] = '\0';
        tasks[i].current_url_idx = 0;
        tasks[i].part_path[0] = '\0';
        tasks[i].fp = NULL;
        tasks[i].easy = NULL;
        tasks[i].dlnow = 0;
        tasks[i].dltotal = (int64_t)tasks[i].expected_size;
    }

    CURLM *multi = curl_multi_init();
    if (!multi) return -1;
    /* Give every active package its own connection instead of multiplexing
     * all streams onto one HTTP/2 connection, which makes one congested or
     * collapsed connection throttle the whole parallel batch. */
    curl_multi_setopt(multi, CURLMOPT_PIPELINING, (long)CURLPIPE_NOTHING);
    curl_multi_setopt(multi, CURLMOPT_MAX_CONCURRENT_STREAMS, 1L);
    curl_multi_setopt(multi, CURLMOPT_MAX_HOST_CONNECTIONS, (long)max_concurrent);
    curl_multi_setopt(multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)max_concurrent);

    axon_download_task_t *slots[32] = {0};
    size_t next_task_idx = 0;
    size_t completed_count = 0;
    int active_count = 0;
    int lines_rendered = 0;
    int64_t last_render_time = 0;
    int64_t last_speed_check = 0;

    while (active_count < max_concurrent && next_task_idx < task_count) {
        axon_download_task_t *t = &tasks[next_task_idx++];
        if (start_download_task(multi, t, is_tty, color) == 0) {
            slots[active_count++] = t;
        } else {
            completed_count++;
        }
    }

    int still_running = 0;
    curl_multi_perform(multi, &still_running);

    while (completed_count < task_count) {
        int numfds = 0;
        curl_multi_poll(multi, NULL, 0, 50, &numfds);
        curl_multi_perform(multi, &still_running);

        CURLMsg *msg;
        int msgs_left = 0;
        while ((msg = curl_multi_info_read(multi, &msgs_left))) {
            if (msg->msg == CURLMSG_DONE) {
                CURL *easy = msg->easy_handle;
                CURLcode result = msg->data.result;
                long http_code = 0;
                curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &http_code);

                axon_download_task_t *task = NULL;
                curl_easy_getinfo(easy, CURLINFO_PRIVATE, (char **)&task);

                curl_multi_remove_handle(multi, easy);
                curl_easy_cleanup(easy);
                task->easy = NULL;

                int write_error = 0;
                if (task->fp) {
                    if (fclose(task->fp) != 0)
                        write_error = errno;
                    task->fp = NULL;
                }

                bool range_rejected = task->resume_from > 0 &&
                    (result == CURLE_RANGE_ERROR || http_code == 416 ||
                     (http_code >= 200 && http_code < 300 && http_code != 206));
                bool success = !write_error && !range_rejected && result == CURLE_OK &&
                               (http_code == 0 || (http_code >= 200 && http_code < 300));
                task->retryable = !write_error && retryable_transfer(result, http_code);
                if (write_error)
                    snprintf(task->error, sizeof(task->error), "writing temporary file: %s", strerror(write_error));
                else if (range_rejected)
                    snprintf(task->error, sizeof(task->error), "server rejected the download range");
                else if (!success && http_code >= 300)
                    snprintf(task->error, sizeof(task->error), "HTTP %ld", http_code);
                else if (!success)
                    snprintf(task->error, sizeof(task->error), "%s", curl_easy_strerror(result));
                if (success && task->expected_size > 0) {
                    struct stat st;
                    if (stat(task->part_path, &st) != 0 || (size_t)st.st_size != task->expected_size) {
                        snprintf(task->error, sizeof(task->error), "downloaded file has an unexpected size");
                        success = false;
                    }
                }

                if (success) {
                    if (rename(task->part_path, task->dest_path) == 0) {
                        task->status = 0; /* done */
                        completed_count++;
                        active_count--;
                        for (int s = 0; s < max_concurrent; s++) {
                            if (slots[s] == task) {
                                slots[s] = NULL;
                                break;
                            }
                        }
                        if (!is_tty) {
                            char sz[32];
                            format_size((curl_off_t)task->dlnow, sz, sizeof(sz));
                            if (color) {
                                printf("  %s::%s Downloaded %s%s%s (%s)\n",
                                       ANSI_BOLD_GREEN, ANSI_RESET, ANSI_BOLD_WHITE, task->display_name ? task->display_name : "package", ANSI_RESET, sz);
                            } else {
                                printf("  :: Downloaded %s (%s)\n", task->display_name ? task->display_name : "package", sz);
                            }
                            fflush(stdout);
                        }
                    } else {
                        snprintf(task->error, sizeof(task->error), "saving download: %s", strerror(errno));
                        unlink(task->part_path);
                        task->status = -1;
                        completed_count++;
                        active_count--;
                        for (int s = 0; s < max_concurrent; s++) {
                            if (slots[s] == task) {
                                slots[s] = NULL;
                                break;
                            }
                        }
                    }
                } else {
                    const char *url = task->urls[task->current_url_idx];
                    bool is_http = strncmp(url, "http://", 7) == 0 ||
                                   strncmp(url, "https://", 8) == 0;
                    bool retry_ip_fallback = !task->ip_fallback && !write_error &&
                        task->dlnow == task->resume_from &&
                        task->active_ipresolve != CURL_IPRESOLVE_WHATEVER &&
                        address_family_fallback_retryable(result, http_code);
                    bool retry_same = task->retry_package && !write_error &&
                        task->attempts < 10 &&
                        (task->retryable || range_rejected ||
                         (result == CURLE_HTTP_RETURNED_ERROR && http_code == 429));

                    if (retry_ip_fallback) {
                        host_set_family_preference(url, CURL_IPRESOLVE_WHATEVER, 0);
                        unlink(task->part_path);
                        task->resume_from = 0;
                        task->ip_fallback = true;
                        if (start_download_task(multi, task, is_tty, color) != 0) {
                            task->status = -1;
                            completed_count++;
                            active_count--;
                            for (int s = 0; s < max_concurrent; s++) {
                                if (slots[s] == task) {
                                    slots[s] = NULL;
                                    break;
                                }
                            }
                        } else {
                            curl_multi_perform(multi, &still_running);
                        }
                    } else {
                        /* Keep partial package data only for another attempt at the same URL. */
                        struct stat partial;
                        if (retry_same && is_http && !range_rejected &&
                            (http_code == 200 || http_code == 206) &&
                            stat(task->part_path, &partial) == 0 && partial.st_size > 0 &&
                            (task->expected_size == 0 || (size_t)partial.st_size < task->expected_size)) {
                            task->resume_from = partial.st_size;
                        } else {
                            unlink(task->part_path);
                            task->resume_from = 0;
                        }

                        if (retry_same) {
                            task->attempts++;
                        } else {
                            task->attempts = 0;
                            task->current_url_idx++;
                            task->ip_fallback = false;
                            task->family_switched = false;
                            task->forced_ipresolve = CURL_IPRESOLVE_WHATEVER;
                            task->reconnect_attempts = 0;
                            task->recovery_attempts = 0;
                        }
                        if (task->current_url_idx < task->url_count) {
                            if (start_download_task(multi, task, is_tty, color) != 0) {
                                task->status = -1;
                                completed_count++;
                                active_count--;
                                for (int s = 0; s < max_concurrent; s++) {
                                    if (slots[s] == task) {
                                        slots[s] = NULL;
                                        break;
                                    }
                                }
                            } else {
                                curl_multi_perform(multi, &still_running);
                            }
                        } else {
                            task->status = -1;
                            completed_count++;
                            active_count--;
                            for (int s = 0; s < max_concurrent; s++) {
                                if (slots[s] == task) {
                                    slots[s] = NULL;
                                    break;
                                }
                            }
                        }
                    }
                }

            }
        }

        int64_t now_ms = get_time_ms();
        if (now_ms - last_speed_check >= 250) {
            last_speed_check = now_ms;
            for (int s = 0; s < max_concurrent; s++) {
                axon_download_task_t *task = slots[s];
                if (!task || task->status != 2 || !task->easy)
                    continue;
                if (!task->urls || task->current_url_idx >= task->url_count)
                    continue;
                const char *url = task->urls[task->current_url_idx];
                if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
                    continue;
                int64_t elapsed = now_ms - task->sample_ms;
                if (elapsed < SLOW_DOWNLOAD_WINDOW_MS)
                    continue;
                int64_t delta = task->dlnow - task->sample_bytes;
                if (delta < 0) delta = 0;
                int64_t bps = delta * 1000 / elapsed;
                char *primary_ip = NULL;
                curl_easy_getinfo((CURL *)task->easy, CURLINFO_PRIMARY_IP, &primary_ip);
                if (!primary_ip || !*primary_ip) {
                    task->sample_ms = now_ms;
                    task->sample_bytes = task->dlnow;
                    continue;
                }
                bool current_is_ipv6 = strchr(primary_ip, ':') != NULL;
                host_record_rate(url, current_is_ipv6, bps);
                if (!host_transfer_is_slow(url, bps) ||
                    task->recovery_attempts >= 6) {
                    task->sample_ms = now_ms;
                    task->sample_bytes = task->dlnow;
                    continue;
                }

                long target = CURL_IPRESOLVE_WHATEVER;
                if (task->reconnect_attempts < 2) {
                    /* A slow flow may just be a bad TCP connection. Retry a
                     * fresh connection on the same family before changing
                     * address families. */
                    target = current_is_ipv6 ? CURL_IPRESOLVE_V6 : CURL_IPRESOLVE_V4;
                    task->reconnect_attempts++;
                    task->forced_ipresolve = target;
                } else {
                    if (!host_switch_family(url, current_is_ipv6, bps, now_ms, &target)) {
                        task->sample_ms = now_ms;
                        task->sample_bytes = task->dlnow;
                        continue;
                    }
                    host_set_family_preference(url, target, now_ms);
                    task->forced_ipresolve = target;
                    task->family_switched = true;
                    task->reconnect_attempts = 0;
                }
                task->ip_fallback = false;
                task->recovery_attempts++;

                struct stat partial;
                if (task->expected_size > 0 &&
                    stat(task->part_path, &partial) == 0 &&
                    (size_t)partial.st_size >= task->expected_size) {
                    task->sample_ms = now_ms;
                    task->sample_bytes = task->dlnow;
                    continue;
                }

                curl_multi_remove_handle(multi, (CURL *)task->easy);
                curl_easy_cleanup((CURL *)task->easy);
                task->easy = NULL;
                if (task->fp) {
                    fclose(task->fp);
                    task->fp = NULL;
                }
                if (stat(task->part_path, &partial) == 0 && partial.st_size > 0) {
                    task->resume_from = partial.st_size;
                } else {
                    unlink(task->part_path);
                    task->resume_from = 0;
                }
                if (start_download_task(multi, task, is_tty, color) != 0) {
                    task->status = -1;
                    completed_count++;
                    active_count--;
                    slots[s] = NULL;
                } else {
                    curl_multi_perform(multi, &still_running);
                }
            }
        }

        while (active_count < max_concurrent && next_task_idx < task_count) {
            axon_download_task_t *next_t = &tasks[next_task_idx++];
            int empty_slot = -1;
            for (int s = 0; s < max_concurrent; s++) {
                if (!slots[s]) {
                    empty_slot = s;
                    break;
                }
            }
            if (empty_slot >= 0 && start_download_task(multi, next_t, is_tty, color) == 0) {
                slots[empty_slot] = next_t;
                active_count++;
                curl_multi_perform(multi, &still_running);
            } else {
                next_t->status = -1;
                completed_count++;
            }
        }

        if (is_tty) {
            if (now_ms - last_render_time >= 100 || completed_count == task_count) {
                render_slots(slots, max_concurrent, &lines_rendered, color, task_count);
                last_render_time = now_ms;
            }
        }
    }

    if (is_tty) {
        if (task_count == 1) {
            printf("\n");
            fflush(stdout);
        } else if (lines_rendered > 0) {
            printf("\033[%dA\r", lines_rendered);
            for (int s = 0; s < lines_rendered; s++) {
                printf("\033[2K\n");
            }
            printf("\033[%dA\r", lines_rendered);
            fflush(stdout);
        }
    }

    curl_multi_cleanup(multi);

    int overall_res = 0;
    for (size_t i = 0; i < task_count; i++) {
        if (tasks[i].status != 0) {
            overall_res = -1;
            break;
        }
    }
    return overall_res;
}
