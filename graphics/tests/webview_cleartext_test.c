/* graphics.webview_cleartext (ADR-0079 step 1): Android's cleartext policy for WebViews (webview_cleartext.c): AOSP's
   host matching, its suffix trap (evilexample.com is no subdomain of example.com), and the rule list's url-filters,
   which the test also runs as POSIX extended expressions (the subset WebKit's content rules take) on URLs.
   Usage: graphics-webview-cleartext-test. Exits 1 after the cases when one failed. */
#include <regex.h>
#include <stdio.h>
#include <string.h>

#include "webview_cleartext.h"

static int failures;

#define EXPECT(condition)                                                                    \
    do {                                                                                     \
        if (!(condition)) {                                                                  \
            fprintf(stderr, "FAILED  %s:%d: %s\n", __func__, __LINE__, #condition);          \
            failures++;                                                                      \
        }                                                                                    \
    } while (0)

/* A config as an app writes one: cleartext refused but for example.com and its subdomains, of which
   secure.example.com alone refuses again, a.secure.example.com's parent permits, 127.0.0.1 and ::1 alone permit.
   AOSP's Domain keeps a name's trailing dot, so dotted.example.net. matches no host. */
static const struct minato_cleartext_domain domains[] = {
    {"example.com", 1, 1},
    {"secure.example.com", 0, 0},
    {"127.0.0.1", 0, 1},
    {"Upper.Example.ORG", 0, 1},
    {"dotted.example.net.", 0, 1},
    {"::1", 0, 1},
};
static const struct minato_cleartext_policy policy = {0, domains, sizeof domains / sizeof domains[0]};

static void aospsHostMatching(void) {
    EXPECT(minato_cleartext_permitted(&policy, "example.com"));
    EXPECT(minato_cleartext_permitted(&policy, "a.example.com"));
    EXPECT(minato_cleartext_permitted(&policy, "a.b.example.com"));
    EXPECT(!minato_cleartext_permitted(&policy, "evilexample.com"));      // the suffix trap
    EXPECT(!minato_cleartext_permitted(&policy, "example.com.evil.net"));
    EXPECT(!minato_cleartext_permitted(&policy, "secure.example.com"));   // exact beats the parent's subdomains
    EXPECT(minato_cleartext_permitted(&policy, "a.secure.example.com"));  // not included: example.com's
    EXPECT(minato_cleartext_permitted(&policy, "EXAMPLE.COM."));          // no case, no trailing dot
    EXPECT(minato_cleartext_permitted(&policy, "upper.example.org"));     // the config's name lower case too
    EXPECT(!minato_cleartext_permitted(&policy, "dotted.example.net"));   // a config name's dot is kept
    EXPECT(!minato_cleartext_permitted(&policy, "dotted.example.net."));
    EXPECT(minato_cleartext_permitted(&policy, "::1"));
    EXPECT(minato_cleartext_permitted(&policy, "127.0.0.1"));
    EXPECT(!minato_cleartext_permitted(&policy, "localhost"));            // a name, never resolved
    EXPECT(!minato_cleartext_permitted(&policy, "127.0.0.2"));
    EXPECT(!minato_cleartext_permitted(&policy, ".example.com"));         // AOSP throws; refused
    EXPECT(!minato_cleartext_permitted(&policy, ""));                     // the default
    EXPECT(!minato_cleartext_permitted(&policy, NULL));
    const struct minato_cleartext_policy open = {1, domains, 1};
    EXPECT(minato_cleartext_permitted(&open, ""));
    EXPECT(minato_cleartext_permitted(&open, "localhost"));
    EXPECT(minato_cleartext_permitted(&open, "a*b.example.org"));  // any host's characters, as a string
    char longest[300];
    memset(longest, 'a', sizeof longest - 1);
    longest[sizeof longest - 1] = '\0';
    EXPECT(!minato_cleartext_permitted(&open, longest));  // longer than DNS takes: refused
}

static void aBrokenPolicyRefusesEverything(void) {
    static const struct minato_cleartext_domain broken[] = {{"example.com", 1, 1}, {"a b\"c", 0, 1}};
    const struct minato_cleartext_policy permissive = {1, broken, 2};
    EXPECT(!minato_cleartext_valid(&permissive));
    EXPECT(!minato_cleartext_permitted(&permissive, "example.com"));
    EXPECT(!minato_cleartext_permitted(&permissive, "localhost"));
    char list[4096];
    const size_t length = minato_cleartext_rule_list(&permissive, 1, list, sizeof list);
    EXPECT(length > 0 && length < sizeof list);
    EXPECT(strstr(list, "ignore-previous-rules") == NULL);  // the blocks alone
    EXPECT(strstr(list, "a b") == NULL);
    static const struct minato_cleartext_domain empty[] = {{"", 0, 1}};
    const struct minato_cleartext_policy blank = {1, empty, 1};
    EXPECT(!minato_cleartext_valid(&blank));
    EXPECT(minato_cleartext_valid(&policy));
    static const struct minato_cleartext_domain unmatched[] = {{".lead.example.com", 1, 1}, {"end.example.com.", 1, 1}};
    const struct minato_cleartext_policy closed = {0, unmatched, 2};
    EXPECT(minato_cleartext_valid(&closed));  // AOSP takes them; they match no host
    EXPECT(!minato_cleartext_permitted(&closed, "a.lead.example.com"));
    EXPECT(!minato_cleartext_permitted(&closed, "a.end.example.com"));
    EXPECT(minato_cleartext_rule_list(&closed, 1, list, sizeof list) < sizeof list);
    EXPECT(strstr(list, "lead") == NULL && strstr(list, "end\\\\.") == NULL);  // no rule for either
}

static void noListWhereNothingIsRefused(void) {
    static const struct minato_cleartext_domain permitting[] = {{"example.com", 1, 1}};
    const struct minato_cleartext_policy open = {1, permitting, 1};
    char list[64] = "x";
    EXPECT(minato_cleartext_rule_list(&open, 1, list, sizeof list) == 0);
    EXPECT(list[0] == '\0');
    const struct minato_cleartext_policy none = {1, NULL, 0};
    EXPECT(minato_cleartext_rule_list(&none, 1, list, sizeof list) == 0);
}

/* The url-filters of `list`, in order, with JSON's backslash escapes undone, and the action that follows each. */
static int filters(const char *list, char out[][512], char actions[][32], int max) {
    int count = 0;
    for (const char *at = list; count < max && (at = strstr(at, "\"url-filter\":\"")) != NULL;) {
        at += strlen("\"url-filter\":\"");
        size_t n = 0;
        for (; *at != '\0' && *at != '"'; at++) {
            if (n + 1 >= 512) {
                fprintf(stderr, "FAILED  a url-filter longer than the test's 511 bytes\n");
                failures++;
                break;
            }
            if (*at == '\\' && at[1] != '\0') at++;
            out[count][n++] = *at;
        }
        out[count][n] = '\0';
        const char *type = strstr(at, "\"type\":\"");
        if (type == NULL) break;
        type += strlen("\"type\":\"");
        size_t t = 0;
        for (; type[t] != '"' && type[t] != '\0' && t + 1 < 32; t++) actions[count][t] = type[t];
        actions[count][t] = '\0';
        count++;
    }
    return count;
}

/* What the list decides for `url`, as WebKit does: the last block or ignore-previous-rules whose filter matches. */
static int blocked(char rules[][512], char actions[][32], int count, const char *url) {
    int result = 0;
    for (int n = 0; n < count; n++) {
        regex_t expression;
        if (regcomp(&expression, rules[n], REG_EXTENDED | REG_ICASE | REG_NOSUB) != 0) {
            fprintf(stderr, "FAILED  not a POSIX extended expression: %s\n", rules[n]);
            failures++;
            continue;
        }
        if (regexec(&expression, url, 0, NULL, 0) == 0) result = strcmp(actions[n], "block") == 0;
        regfree(&expression);
    }
    return result;
}

/* Whether `policy`'s list decides each of `urls` (a URL and its host as NSURL gives it) as the matcher does. */
static void agrees(const struct minato_cleartext_policy *checked, const char *const urls[][2], size_t total) {
    static char list[16384];
    const size_t length = minato_cleartext_rule_list(checked, 1, list, sizeof list);
    EXPECT(length > 0 && length < sizeof list);
    static char rules[48][512];
    char actions[48][32];
    const int count = filters(list, rules, actions, 48);
    EXPECT(count >= 2);
    for (size_t n = 0; n < total; n++) {
        const int refused = !minato_cleartext_permitted(checked, urls[n][1]);
        if (blocked(rules, actions, count, urls[n][0]) != refused) {
            fprintf(stderr, "FAILED  %s: the list %s, the matcher %s\n", urls[n][0],
                    refused ? "lets it through" : "blocks it", refused ? "refuses" : "permits");
            failures++;
        }
    }
}

static void theRuleListDecidesAsTheMatcher(void) {
    char list[8192];
    const size_t length = minato_cleartext_rule_list(&policy, 1, list, sizeof list);
    EXPECT(length > 0 && length < sizeof list);
    EXPECT(list[0] == '[' && list[length - 1] == ']');
    EXPECT(strstr(list, "\"document\"") == NULL);  // navigations are the delegate's
    EXPECT(strstr(list, "example\\\\.com") != NULL);  // the dots escaped, in JSON
    static char rules[48][512];
    char actions[48][32];
    const int count = filters(list, rules, actions, 48);
    EXPECT(count >= 2);
    static const char *const urls[][2] = {
        {"http://example.com/", "example.com"},
        {"http://a.example.com:8080/x", "a.example.com"},
        {"http://evilexample.com/", "evilexample.com"},
        {"http://example.com.evil.net/", "example.com.evil.net"},
        {"http://secure.example.com/", "secure.example.com"},
        {"http://a.secure.example.com/", "a.secure.example.com"},
        {"http://127.0.0.1:4711/data", "127.0.0.1"},
        {"http://127.0.0.12/", "127.0.0.12"},
        {"http://localhost:4711/", "localhost"},
        {"http://upper.example.org/", "upper.example.org"},
        {"ws://example.com/socket", "example.com"},
        {"ws://evilexample.com/socket", "evilexample.com"},
        {"ws://localhost:4711/ws", "localhost"},
        // user info before the host, which the URL's host leaves out
        {"http://example.com:1@evil.com/", "evil.com"},
        {"http://a.example.com:1@evil.com/x", "evil.com"},
        {"http://u@example.com/", "example.com"},
        {"http://u:p@a.example.com:8080/", "a.example.com"},
        {"http://u@localhost/", "localhost"},
        {"http://example.com@localhost/", "localhost"},
        // a trailing dot, which WebKit's canonical URL keeps
        {"http://example.com./", "example.com."},
        {"http://a.example.com.:80/x", "a.example.com."},
        {"http://secure.example.com./", "secure.example.com."},
        {"http://dotted.example.net/", "dotted.example.net"},
        {"http://[::1]:4711/", "::1"},
        {"http://[::2]/", "::2"},
        {"HTTP://Example.COM/", "Example.COM"},
        {"http://evil.com/?to=http://example.com/", "evil.com"},
    };
    agrees(&policy, urls, sizeof urls / sizeof urls[0]);
    EXPECT(!blocked(rules, actions, count, "https://localhost/"));
    EXPECT(!blocked(rules, actions, count, "wss://localhost/"));
    char small[16];
    EXPECT(minato_cleartext_rule_list(&policy, 1, small, sizeof small) == length);  // snprintf's length
    EXPECT(strlen(small) == sizeof small - 1);
}

/* A default that permits, with domains that refuse: the blocks must find the host behind user info and a dot too. */
static void aPermittingDefaultsBlocksFindTheHost(void) {
    static const struct minato_cleartext_domain refusing[] = {
        {"evil.com", 1, 0},
        {"bad.org", 0, 0},
        {"ok.evil.com", 0, 1},
    };
    const struct minato_cleartext_policy permissive = {1, refusing, 3};
    static const char *const urls[][2] = {
        {"http://evil.com/", "evil.com"},
        {"http://u@evil.com/", "evil.com"},
        {"http://u:p@a.evil.com/", "a.evil.com"},
        {"ws://u@bad.org/", "bad.org"},
        {"http://evil.com./", "evil.com."},
        {"http://a.evil.com./x", "a.evil.com."},
        {"http://bad.org.:8080/", "bad.org."},
        {"http://ok.evil.com/", "ok.evil.com"},
        {"http://u@ok.evil.com./", "ok.evil.com."},
        {"http://notevil.com/", "notevil.com"},
        {"http://bad.org.uk/", "bad.org.uk"},
        {"http://x.bad.org/", "x.bad.org"},
        {"http://bad.org@good.net/", "good.net"},
    };
    agrees(&permissive, urls, sizeof urls / sizeof urls[0]);
}

/* The handler's views: ws:// alone, decided as the matcher; http:// never blocked. */
static void aHandlersViewGetsTheWebSocketRulesAlone(void) {
    char list[8192];
    EXPECT(minato_cleartext_rule_list(&policy, 0, list, sizeof list) > 0);
    EXPECT(strstr(list, "^http:") == NULL);
    static char rules[48][512];
    char actions[48][32];
    const int count = filters(list, rules, actions, 48);
    EXPECT(count >= 1);
    EXPECT(blocked(rules, actions, count, "ws://localhost/x"));
    EXPECT(!blocked(rules, actions, count, "ws://127.0.0.1:4711/x"));
    EXPECT(!blocked(rules, actions, count, "http://localhost/x"));
}

/* What Chromium reports, as the AVD showed it (webview-cleartext-test and its target-27 twin). */
static void mixedContentIsBlockedOrUpgradedFirst(void) {
    const int always = MINATO_MIXED_CONTENT_ALWAYS_ALLOW, never = MINATO_MIXED_CONTENT_NEVER_ALLOW,
              compatible = MINATO_MIXED_CONTENT_COMPATIBILITY_MODE;
    // An http page: every refused load is reported, images too; a permitted one never.
    EXPECT(minato_cleartext_reported(&policy, "localhost", 0, never, MINATO_CLEARTEXT_IMAGE));
    EXPECT(minato_cleartext_reported(&policy, "localhost", 0, never, MINATO_CLEARTEXT_OTHER));
    EXPECT(minato_cleartext_reported(&policy, "localhost", 0, never, MINATO_CLEARTEXT_FRAME));
    EXPECT(!minato_cleartext_reported(&policy, "127.0.0.1", 0, never, MINATO_CLEARTEXT_OTHER));
    // An https page to the loopback: no mixed content, so as on an http page.
    EXPECT(minato_cleartext_reported(&policy, "localhost", 1, never, MINATO_CLEARTEXT_IMAGE));
    EXPECT(minato_cleartext_reported(&policy, "a.localhost", 1, compatible, MINATO_CLEARTEXT_OTHER));
    EXPECT(minato_cleartext_reported(&policy, "127.0.0.2", 1, never, MINATO_CLEARTEXT_OTHER));
    EXPECT(!minato_cleartext_reported(&policy, "::1", 1, never, MINATO_CLEARTEXT_FRAME));  // permitted here
    const struct minato_cleartext_policy closed = {0, NULL, 0};
    EXPECT(minato_cleartext_reported(&closed, "::1", 1, never, MINATO_CLEARTEXT_FRAME));
    // An https page to another host: blocked first but in ALWAYS_ALLOW, images upgraded in every mode.
    EXPECT(!minato_cleartext_reported(&policy, "192.168.1.20", 1, never, MINATO_CLEARTEXT_OTHER));
    EXPECT(!minato_cleartext_reported(&policy, "192.168.1.20", 1, compatible, MINATO_CLEARTEXT_FRAME));
    EXPECT(minato_cleartext_reported(&policy, "192.168.1.20", 1, always, MINATO_CLEARTEXT_OTHER));
    EXPECT(minato_cleartext_reported(&policy, "192.168.1.20", 1, always, MINATO_CLEARTEXT_FRAME));
    EXPECT(!minato_cleartext_reported(&policy, "192.168.1.20", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(!minato_cleartext_reported(&policy, "localhost.evil.net", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(!minato_cleartext_reported(&policy, "127.0.0.1.evil.net", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(!minato_cleartext_reported(&policy, "1127.0.0.1", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(!minato_cleartext_reported(&policy, "0127.0.0.1", 1, always, MINATO_CLEARTEXT_IMAGE));  // not canonical
    EXPECT(!minato_cleartext_reported(&policy, "127.0.0.01", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(!minato_cleartext_reported(&policy, "127.0.1", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(!minato_cleartext_reported(&policy, "127.0.0.256", 1, always, MINATO_CLEARTEXT_IMAGE));
    EXPECT(minato_cleartext_reported(&policy, "127.255.0.10", 1, always, MINATO_CLEARTEXT_IMAGE));
    // A broken policy refuses, and reports, every load an http page makes.
    static const struct minato_cleartext_domain broken[] = {{"a b", 0, 1}};
    const struct minato_cleartext_policy invalid = {1, broken, 1};
    EXPECT(minato_cleartext_reported(&invalid, "example.com", 0, always, MINATO_CLEARTEXT_OTHER));
}

int main(void) {
    aospsHostMatching();
    aBrokenPolicyRefusesEverything();
    noListWhereNothingIsRefused();
    theRuleListDecidesAsTheMatcher();
    aPermittingDefaultsBlocksFindTheHost();
    aHandlersViewGetsTheWebSocketRulesAlone();
    mixedContentIsBlockedOrUpgradedFirst();
    if (failures > 0) {
        fprintf(stderr, "%d failed\n", failures);
        return 1;
    }
    printf("webview_cleartext: all passed\n");
    return 0;
}
