/* ADR-0079 step 1: Android's cleartext policy for the guest's WebViews, as webview_cleartext.h has it. */
#include "webview_cleartext.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

/* A config's domain as AOSP's Domain has it, lower case, into `out` (MINATO_CLEARTEXT_HOST_MAX + 1 bytes): 1 when it
   can match a host; 0 when it never does (a leading or trailing dot, which getConfigForHostname's host never has, or
   longer than any host this file compares); -1 when the policy is malformed (empty, or a character a URL's host and
   the rule list's pattern do not take). */
static int config_name(const char *name, char *out) {
    if (name == NULL || name[0] == '\0') return -1;
    const size_t length = strlen(name);
    for (size_t n = 0; n < length; n++) {
        const char c = name[n];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
              c == '_' || c == ':')) {
            return -1;
        }
    }
    if (length > MINATO_CLEARTEXT_HOST_MAX || name[0] == '.' || name[length - 1] == '.') return 0;
    for (size_t n = 0; n <= length; n++) out[n] = lower(name[n]);
    return 1;
}

/* A URL's host as getConfigForHostname compares it, lower case and without one trailing dot, into `out`; 0 for a host
   it refuses (empty, or beginning with a dot) or one longer than DNS takes, which is refused too. */
static int url_host(const char *host, char *out) {
    size_t length = strlen(host);
    if (length > 0 && host[length - 1] == '.') length--;
    if (length == 0 || length > MINATO_CLEARTEXT_HOST_MAX || host[0] == '.') return 0;
    for (size_t n = 0; n < length; n++) out[n] = lower(host[n]);
    out[length] = '\0';
    return 1;
}

int minato_cleartext_valid(const struct minato_cleartext_policy *policy) {
    if (policy == NULL || (policy->count > 0 && policy->domains == NULL)) return 0;
    char name[MINATO_CLEARTEXT_HOST_MAX + 1];
    for (size_t n = 0; n < policy->count; n++) {
        if (config_name(policy->domains[n].host, name) < 0) return 0;
    }
    return 1;
}

int minato_cleartext_permitted(const struct minato_cleartext_policy *policy, const char *host) {
    if (!minato_cleartext_valid(policy)) return 0;
    if (host == NULL || host[0] == '\0') return policy->permitted != 0;
    char wanted[MINATO_CLEARTEXT_HOST_MAX + 1];
    if (!url_host(host, wanted)) return 0;
    const size_t length = strlen(wanted);
    const struct minato_cleartext_domain *best = NULL;
    size_t best_length = 0;
    char name[MINATO_CLEARTEXT_HOST_MAX + 1];
    for (size_t n = 0; n < policy->count; n++) {
        const struct minato_cleartext_domain *domain = &policy->domains[n];
        if (config_name(domain->host, name) != 1) continue;
        const size_t domain_length = strlen(name);
        if (strcmp(name, wanted) == 0) return domain->permitted != 0;
        if (domain->subdomains && length > domain_length && strcmp(wanted + length - domain_length, name) == 0 &&
            wanted[length - domain_length - 1] == '.' && (best == NULL || domain_length > best_length)) {
            best = domain;
            best_length = domain_length;
        }
    }
    return best != NULL ? best->permitted != 0 : policy->permitted != 0;
}

/* The rule list as it is written: snprintf's way, its whole length counted past a short buffer. */
struct writer {
    char *out;
    size_t size;
    size_t length;
};

static void put(struct writer *writer, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    const size_t left = writer->length < writer->size ? writer->size - writer->length : 0;
    const int written = vsnprintf(left > 0 ? writer->out + writer->length : NULL, left, format, arguments);
    va_end(arguments);
    if (written > 0) writer->length += (size_t)written;
}

/* The requests WebKit fetches itself, a CSP report's too (macOS 27's WebKit takes the type); a navigation
   ("document") is the navigation delegate's. */
static const char kTypes[] =
    "[\"image\",\"style-sheet\",\"script\",\"font\",\"raw\",\"svg-document\",\"media\",\"ping\",\"fetch\","
    "\"websocket\",\"csp-report\",\"other\"]";

static void rule(struct writer *writer, const char *scheme, const char *host, int subdomains, int block) {
    put(writer, "%s{\"trigger\":{\"url-filter\":\"^%s://", writer->length > 1 ? "," : "", scheme);
    if (host != NULL) {
        /* The host as a string, after the user info a URL may carry (WebKit's canonical URL percent-encodes '/', ':'
           and '@' in it): subdomains as any labels and a dot before it, then the host's end, which may be a dot, a
           port, and the path's '/', which a URL of these schemes always has. An IPv6 address is in brackets in a URL.
           Its dots escaped, in JSON (the name has no other special character). */
        put(writer, "([^/:@]*(:[^/:@]*)?@)?");
        if (subdomains) put(writer, "([^/:@]*\\\\.)?");
        const int address = strchr(host, ':') != NULL;
        if (address) put(writer, "\\\\[");
        for (const char *c = host; *c != '\0'; c++) {
            if (*c == '.') {
                put(writer, "\\\\.");
            } else {
                put(writer, "%c", *c);
            }
        }
        put(writer, address ? "\\\\]" : "");
        put(writer, "\\\\.?(:[0-9]+)?/");
    }
    put(writer, "\",\"resource-type\":%s},\"action\":{\"type\":\"%s\"}}", kTypes,
        block ? "block" : "ignore-previous-rules");
}

size_t minato_cleartext_rule_list(const struct minato_cleartext_policy *policy, int http, char *out, size_t size) {
    struct writer writer = {out, size, 0};
    if (size > 0) out[0] = '\0';
    const int valid = minato_cleartext_valid(policy);
    if (valid) {
        int refusing = !policy->permitted;
        for (size_t n = 0; n < policy->count && !refusing; n++) refusing = !policy->domains[n].permitted;
        if (!refusing) return 0;
    }
    static const char *const kSchemes[] = {"http", "ws"};
    put(&writer, "[");
    for (size_t s = http ? 0 : 1; s < 2; s++) {
        if (!valid || !policy->permitted) rule(&writer, kSchemes[s], NULL, 0, 1);
        if (!valid) continue;
        /* From the shortest name to the longest, an exact domain after the subdomains' of its length: WebKit's last
           matching rule decides, so the most specific one does, as getConfigForHostname's choice. */
        char name[MINATO_CLEARTEXT_HOST_MAX + 1];
        for (size_t length = 1; length <= MINATO_CLEARTEXT_HOST_MAX; length++) {
            for (int exact = 0; exact < 2; exact++) {
                for (size_t n = 0; n < policy->count; n++) {
                    const struct minato_cleartext_domain *domain = &policy->domains[n];
                    if (config_name(domain->host, name) != 1 || strlen(name) != length ||
                        (domain->subdomains != 0) == exact) {
                        continue;
                    }
                    rule(&writer, kSchemes[s], name, domain->subdomains, !domain->permitted);
                }
            }
        }
    }
    put(&writer, "]");
    if (size > 0 && writer.length >= size) out[size - 1] = '\0';
    return writer.length;
}

/* Whether `host` is the loopback as Chromium's IsLocalhost has it: localhost, a name under it, 127.0.0.0/8 or ::1. */
static int loopback(const char *host) {
    char name[MINATO_CLEARTEXT_HOST_MAX + 1];
    if (host == NULL || !url_host(host, name)) return 0;
    const size_t length = strlen(name);
    if (strcmp(name, "localhost") == 0 || strcmp(name, "::1") == 0 ||
        (length > 10 && strcmp(name + length - 10, ".localhost") == 0)) {
        return 1;
    }
    /* A dotted quad as a URL's canonical host has it: four decimal parts of 0 to 255, none with a leading zero. */
    unsigned parts = 0, value = 0, digits = 0;
    for (const char *c = name;; c++) {
        if (*c >= '0' && *c <= '9') {
            if ((digits > 0 && value == 0) || ++digits > 3) return 0;
            value = value * 10u + (unsigned)(*c - '0');
            if (value > 255) return 0;
        } else if ((*c == '.' || *c == '\0') && digits > 0) {
            if (parts == 0 && value != 127) return 0;
            parts++;
            value = digits = 0;
            if (*c == '\0') return parts == 4;
        } else {
            return 0;
        }
    }
}

int minato_cleartext_reported(const struct minato_cleartext_policy *policy, const char *host, int secure_page,
                              int mixed_mode, enum minato_cleartext_load load) {
    if (minato_cleartext_permitted(policy, host)) return 0;
    if (secure_page && !loopback(host)) {
        return mixed_mode == MINATO_MIXED_CONTENT_ALWAYS_ALLOW && load != MINATO_CLEARTEXT_IMAGE;
    }
    return 1;
}
