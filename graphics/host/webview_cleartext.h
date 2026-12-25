/* ADR-0079 step 1: Android's cleartext policy for the guest's WebViews (webview.m), in plain C so that the Mac's tests
   run it (graphics.webview_cleartext). The guest hands each view its app's network security config as AOSP parsed
   it (NetworkSecurityConfigProvider's ManifestConfigSource): the default's cleartextTrafficPermitted and every
   domain-config's host, includeSubdomains and cleartextTrafficPermitted. The host then
   - decides a navigation's or a fetched request's http:// URL with minato_cleartext_permitted, AOSP's
     ApplicationConfig.getConfigForHostname: the host's name compared as a string, lower case and without a trailing
     dot, never resolved (localhost is not 127.0.0.1), with each domain's name lower case as AOSP's Domain keeps it
     (a domain with a leading or trailing dot matches no host); an exact domain first, else the longest domain whose
     subdomains it includes, else the default;
   - stops what WebKit fetches itself (images, scripts, stylesheets, fetches, WebSockets) with a WKContentRuleList
     whose JSON minato_cleartext_rule_list writes: a block of every http:// and ws:// request, then each domain's
     rule from the shortest name to the longest, so that the most specific one wins, as there. Each rule finds the
     host after a URL's user info and takes a trailing dot and a port after it, as WebKit's canonical URL has them.
     Navigations
     ("document") are left to the navigation delegate, which reports them as Chromium does. A view whose http goes
     through the host's scheme handler (an app that answers requests itself) gets the ws:// rules alone: the handler
     asks the app first and checks what it passes, as Chromium checks only what shouldInterceptRequest leaves;
   - tells which refused loads Chromium reports with onReceivedError(ERR_CLEARTEXT_NOT_PERMITTED), with
     minato_cleartext_reported: mixed content is blocked or upgraded before the policy is asked.
   Fail closed: a domain with an empty name or a character outside a host name's (letters, digits, '-', '.', '_', and
   an IPv6 address's ':') makes the whole policy refuse cleartext, in both functions, and so does a URL's host longer
   than DNS takes. */
#ifndef MINATO_GRAPHICS_WEBVIEW_CLEARTEXT_H
#define MINATO_GRAPHICS_WEBVIEW_CLEARTEXT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The longest host compared (DNS's 253); a longer URL host is refused, a longer domain matches nothing. */
#define MINATO_CLEARTEXT_HOST_MAX 253u

struct minato_cleartext_domain {
    const char *host;  /* as the config names it; compared without case */
    int subdomains;    /* includeSubdomains */
    int permitted;     /* the domain-config's cleartextTrafficPermitted, its parent's where it names none */
};

struct minato_cleartext_policy {
    int permitted;  /* the default's (base-config's, else the manifest's) cleartextTrafficPermitted */
    const struct minato_cleartext_domain *domains;
    size_t count;
};

/* Whether `policy` is well formed: every domain's name not empty and of a host name's characters. */
int minato_cleartext_valid(const struct minato_cleartext_policy *policy);

/* Whether cleartext to `host` (a URL's host, IPv6 without brackets) is permitted. A null or empty host takes the
   default, a host that begins with '.' is refused (AOSP throws there), and so is every host of an invalid policy. */
int minato_cleartext_permitted(const struct minato_cleartext_policy *policy, const char *host);

/* Writes the WKContentRuleList JSON for `policy` into `out` (`size` bytes, always terminated when size > 0), as
   snprintf does, and returns its length; 0 when nothing is to be blocked (a default that permits and no domain that
   refuses), so that the view gets no list. An invalid policy gets the blocks alone. Without `http`, the ws:// rules
   alone. */
size_t minato_cleartext_rule_list(const struct minato_cleartext_policy *policy, int http, char *out, size_t size);

/* Android's WebSettings.setMixedContentMode values. */
#define MINATO_MIXED_CONTENT_ALWAYS_ALLOW 0
#define MINATO_MIXED_CONTENT_NEVER_ALLOW 1
#define MINATO_MIXED_CONTENT_COMPATIBILITY_MODE 2

enum minato_cleartext_load {
    MINATO_CLEARTEXT_FRAME,  /* a main frame or a subframe */
    MINATO_CLEARTEXT_IMAGE,  /* <img>, which Chromium upgrades to https as mixed content */
    MINATO_CLEARTEXT_OTHER,  /* a script, a stylesheet, a fetch */
};

/* Whether Chromium reports an http:// load to `host` with onReceivedError(ERR_CLEARTEXT_NOT_PERMITTED): the policy
   refuses the host, and the load is no mixed content, which Chromium blocks or upgrades first without that error.
   A load from a page of https (`secure_page`) to a host other than the loopback (localhost, *.localhost,
   127.0.0.0/8, ::1) is mixed content: reported only in MIXED_CONTENT_ALWAYS_ALLOW, and never for an image (the AVD:
   an https page's http image fails in every mode, unseen by the server, and is no cleartext error). */
int minato_cleartext_reported(const struct minato_cleartext_policy *policy, const char *host, int secure_page,
                              int mixed_mode, enum minato_cleartext_load load);

#ifdef __cplusplus
}
#endif

#endif
