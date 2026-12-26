package io.github.kisame76.minato.test.webviewoverride;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.graphics.Bitmap;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Log;
import android.webkit.JavascriptInterface;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import java.io.BufferedReader;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.io.UnsupportedEncodingException;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.URLDecoder;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.Locale;
import java.util.Map;
import java.util.TreeSet;

/**
 * When a WebView asks its app before a navigation (WebViewClient.shouldOverrideUrlLoading), with pages the app serves
 * itself over http on 127.0.0.1 (origin A), so that no network is needed. Each round loads a page of A, whose script
 * may navigate on its own, and logs every call of shouldOverrideUrlLoading with what its request says, and the
 * client's onPageStarted, onPageFinished and onReceivedError: the app's own load, its reload, back and forward, a
 * script's navigation, a link a script clicks and a server's redirect after it, a form's POST and GET, the app's own
 * scheme myapp, which the client takes (the page stays, also at the end of a redirect, as a sign-in ends) or leaves to
 * the WebView, subframes of each scheme, a script's reload, a script the app runs, fragments of the page itself, the
 * app's loadDataWithBaseURL and loadData, a client that loads the URL itself (the same or another) and returns true,
 * the app's own scheme at the end of a chain of redirects, a client that has only the old form (a String), and a
 * WebView without a client, which refuses a script's navigation without a gesture and asks the activity to start what
 * a redirect leads to (the activity logs the intent, starts no browser and lets the start of myapp fail, as no
 * activity handles it). It ends with "done". The origin is written A.
 */
public class OverrideActivity extends Activity {
    private static final String TAG = "webview-override-test";
    /** Browser.EXTRA_APPLICATION_ID. */
    private static final String APPLICATION_ID = "com.android.browser.application_id";
    /** How long a round waits for its end before it says so and the next one starts. */
    private static final long ROUND_TIMEOUT_MS = 8000;

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Runnable mNext = this::next;
    private final Runnable mTimeout = () -> {
        log("timeout");
        next();
    };
    private ServerSocket mServer;
    private String mOrigin;
    private WebView mView;
    private int mRound;
    /** The URL whose onPageFinished ends the round, else null. */
    private String mEndUrl;
    /** Whether a message of the page ends the round. */
    private boolean mEndByPage;
    /** Whether the client takes the URLs of the scheme myapp (returns true for them). */
    private boolean mTake;
    /**
     * Where the client loads a page of /plain itself, returning true, as apps commonly do: "" for the same URL, else a
     * path of A; null for none.
     */
    private String mLoad;

    private void log(String line) {
        Log.i(TAG, "round " + mRound + " " + line);
    }

    /** The URL with the loopback's origin written A; a base64 data URL as its type (its page holds the port). */
    private String named(String url) {
        if (url == null) return "null";
        if (url.startsWith("data:") && url.contains(";base64,")) return url.substring(0, url.indexOf(',') + 1) + "...";
        return url.replace(mOrigin, "A");
    }

    private static String yes(boolean value) {
        return value ? "yes" : "no";
    }

    private static String q(String value) {
        try {
            return URLEncoder.encode(value, "UTF-8");
        } catch (UnsupportedEncodingException e) {
            throw new IllegalStateException(e);
        }
    }

    public final class Bridge {
        @JavascriptInterface
        public void postMessage(String text) {
            mHandler.post(() -> {
                log("page " + named(text));
                if (mEndByPage) {
                    end();
                }
            });
        }
    }

    /** The client of each round but the last ones: the page's callbacks, logged. */
    private class Pages extends WebViewClient {
        @Override
        public void onPageStarted(WebView view, String url, Bitmap favicon) {
            log("started " + named(url));
        }

        @Override
        public void onPageFinished(WebView view, String url) {
            log("finished " + named(url));
            if (mEndUrl != null && mEndUrl.equals(url)) {
                end();
            }
        }

        @Override
        public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
            log("error " + error.getErrorCode() + " " + error.getDescription()
                    + (request.isForMainFrame() ? " main " : " sub ") + named(request.getUrl().toString()));
        }
    }

    /** A client with the request's form. */
    private final class Client extends Pages {
        @Override
        public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            String url = request.getUrl().toString();
            Map<String, String> headers = request.getRequestHeaders();
            String load = null;
            if (mLoad != null && url.startsWith(mOrigin + "/plain")) {
                load = mLoad.isEmpty() ? url : mOrigin + mLoad;
            }
            boolean take = (mTake && url.startsWith("myapp:")) || load != null;
            log("override " + named(url) + " main " + yes(request.isForMainFrame()) + " redirect "
                    + yes(request.isRedirect()) + " gesture " + yes(request.hasGesture()) + " "
                    + request.getMethod() + " headers "
                    + (headers == null ? "null" : new TreeSet<>(headers.keySet()).toString())
                    + (load != null ? ", loads " + named(load) : take ? ", taken" : ""));
            if (load != null) {
                view.loadUrl(load);
            }
            return take;
        }
    }

    /** A client with the old form alone, a String. */
    private final class OldClient extends Pages {
        @Override
        @SuppressWarnings("deprecation")
        public boolean shouldOverrideUrlLoading(WebView view, String url) {
            boolean take = url.startsWith("myapp:");
            log("override(String) " + named(url) + (take ? ", taken" : ""));
            return take;
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        try {
            mServer = new ServerSocket(0, 50, InetAddress.getByName("127.0.0.1"));
        } catch (IOException e) {
            Log.i(TAG, "no server: " + e.getClass().getSimpleName());
            return;
        }
        mOrigin = "http://127.0.0.1:" + mServer.getLocalPort();
        serve();
        mView = view();
        mView.setWebViewClient(new Client());
        setContentView(mView);
        next();
    }

    private WebView view() {
        WebView view = new WebView(this);
        view.getSettings().setJavaScriptEnabled(true);
        view.addJavascriptInterface(new Bridge(), "nativeBridge");
        return view;
    }

    /** A WebView without a client asks the activity to start a link: logged, and only myapp's start is tried. */
    @Override
    public void startActivity(Intent intent) {
        startActivity(intent, null);
    }

    @Override
    public void startActivity(Intent intent, Bundle options) {
        String app = intent.getStringExtra(APPLICATION_ID);
        log("startActivity " + intent.getAction() + " " + named(intent.getDataString()) + " categories "
                + intent.getCategories() + " component " + intent.getComponent() + " selector "
                + yes(intent.getSelector() != null) + " flags 0x" + Integer.toHexString(intent.getFlags()) + " app "
                + (getPackageName().equals(app) ? "this" : app));
        if (!"myapp".equals(intent.getScheme())) {
            return;  // a browser would take the link: none starts, so the test's activity stays in front
        }
        try {
            super.startActivity(intent, options);
        } catch (ActivityNotFoundException e) {
            log("startActivity " + e.getClass().getSimpleName());
            throw e;
        }
    }

    /** The round ends a moment later, so that its last callbacks stay its own. */
    private void end() {
        mHandler.removeCallbacks(mTimeout);
        mHandler.removeCallbacks(mNext);
        mEndUrl = null;
        mEndByPage = false;
        mHandler.postDelayed(mNext, 300);
    }

    private void endAt(String url) {
        mEndUrl = url;
        mHandler.postDelayed(mTimeout, ROUND_TIMEOUT_MS);
    }

    private void endByPage() {
        mEndByPage = true;
        mHandler.postDelayed(mTimeout, ROUND_TIMEOUT_MS);
    }

    /** A round without an end of its own: the next one starts after `ms`. */
    private void quiet(long ms) {
        mHandler.postDelayed(mNext, ms);
    }

    private void next() {
        mHandler.removeCallbacks(mTimeout);
        mHandler.removeCallbacks(mNext);
        mEndUrl = null;
        mEndByPage = false;
        mRound++;
        String a = mOrigin;
        switch (mRound) {
            case 1:  // the app's own load: no call; then the page's script navigates
                endAt(a + "/plain?n=1");
                mView.loadUrl(a + "/go?to=" + q("/plain?n=1"));
                break;
            case 2:  // the app's reload: no call
                endAt(a + "/plain?n=1");
                mView.reload();
                break;
            case 3:  // a server's redirect of the app's load: a call for the redirect alone
                endAt(a + "/plain?n=3");
                mView.loadUrl(a + "/redirect?to=" + q("/plain?n=3"));
                break;
            case 4:  // back: no call
                endAt(a + "/plain?n=1");
                mView.goBack();
                break;
            case 5:  // forward: no call
                endAt(a + "/plain?n=3");
                mView.goForward();
                break;
            case 6:  // a link a script clicks, which the server redirects: a call for each
                endAt(a + "/plain?n=6");
                mView.loadUrl(a + "/click?to=" + q("/redirect?to=" + q("/plain?n=6")));
                break;
            case 7:  // a form's POST: no call
                endAt(a + "/plain");
                mView.loadUrl(a + "/form?method=post");
                break;
            case 8:  // a form's GET: a call
                endAt(a + "/plain?n=get");
                mView.loadUrl(a + "/form?method=get");
                break;
            case 9:  // the app's own scheme, which the client takes: the page stays
                mTake = true;
                endByPage();
                mView.loadUrl(a + "/go?to=" + q("myapp://callback?code=9"));
                break;
            case 10:  // the app's own scheme at the end of a redirect, as a sign-in ends: taken, nothing loads
                quiet(2000);
                mView.loadUrl(a + "/redirect?to=" + q("myapp://callback?code=10"));
                break;
            case 11:  // the same scheme left to the WebView: no handler for it
                mTake = false;
                quiet(3000);
                mView.loadUrl(a + "/go?to=" + q("myapp://callback?code=11"));
                break;
            case 12:  // subframes: a call only for the schemes other than http, https and about
                mTake = true;
                endByPage();
                mView.loadUrl(a + "/frames");
                break;
            case 13:  // the page's script reloads it
                endByPage();
                mView.loadUrl(a + "/reload");
                break;
            case 14:  // the app's own script navigates
                endAt(a + "/plain?n=14");
                mView.evaluateJavascript("location.href = '/plain?n=14'", null);
                break;
            case 15:  // fragments of the page itself, by a script and by a link: no call
                endByPage();
                mView.loadUrl(a + "/hash");
                break;
            case 16:  // the app's loadDataWithBaseURL: no call; then the page's script navigates
                endAt(a + "/plain?n=16");
                mView.loadDataWithBaseURL(a + "/data", page("data", "later(() => { location.href = '/plain?n=16';"
                        + " stay(); });"), "text/html", "utf-8", null);
                break;
            case 17:  // the app's loadData: no call; then the page's script navigates
                endAt(a + "/plain?n=17");
                mView.loadData(Base64.encodeToString(page("data", "later(() => { location.href = "
                        + js(a + "/plain?n=17") + "; stay(); });").getBytes(StandardCharsets.UTF_8),
                        Base64.NO_WRAP), "text/html", "base64");
                break;
            case 18:  // the client loads the same URL itself and returns true: one load, no second question
                mLoad = "";
                endAt(a + "/plain?n=18");
                mView.loadUrl(a + "/go?to=" + q("/plain?n=18"));
                break;
            case 19:  // the client loads another URL instead and returns true
                mLoad = "/plain?n=instead";
                endAt(a + "/plain?n=instead");
                mView.loadUrl(a + "/go?to=" + q("/plain?n=19"));
                break;
            case 20:  // the app's own scheme at the end of a chain of redirects, which a script starts: a sign-in
                mLoad = null;
                endByPage();
                mView.loadUrl(a + "/go?to=" + q("/redirect?to=" + q("/redirect?to=" + q("myapp://callback?code=20"))));
                break;
            case 21:  // a client with the old form alone
                mView.setWebViewClient(new OldClient());
                endAt(a + "/plain?n=21");
                mView.loadUrl(a + "/go?to=" + q("/plain?n=21"));
                break;
            case 22:  // the old form takes the app's own scheme: the page stays
                endByPage();
                mView.loadUrl(a + "/go?to=" + q("myapp://callback?code=22"));
                break;
            case 23: {  // a WebView without a client: a script's navigation without a gesture is refused
                WebView bare = view();
                setContentView(bare);
                mView.destroy();
                mView = bare;
                endByPage();
                mView.loadUrl(a + "/go?to=" + q("/plain?n=23"));
                break;
            }
            case 24:  // a redirect: the activity is asked to start the link, and the WebView stays
                quiet(2000);
                mView.loadUrl(a + "/redirect?to=" + q("/plain?n=24"));
                break;
            case 25:  // a redirect to the app's own scheme, which no activity handles
                quiet(2500);
                mView.loadUrl(a + "/redirect?to=" + q("myapp://callback?code=25"));
                break;
            default:
                Log.i(TAG, "done");
        }
    }

    // The server

    private void serve() {
        Thread thread = new Thread(() -> {
            while (true) {
                try {
                    Socket socket = mServer.accept();
                    new Thread(() -> answer(socket)).start();
                } catch (IOException e) {
                    return;
                }
            }
        });
        thread.setDaemon(true);
        thread.start();
    }

    private static String param(String query, String name) {
        if (query == null) {
            return null;
        }
        for (String pair : query.split("&")) {
            int equals = pair.indexOf('=');
            if (equals > 0 && pair.substring(0, equals).equals(name)) {
                try {
                    return URLDecoder.decode(pair.substring(equals + 1), "UTF-8");
                } catch (UnsupportedEncodingException e) {
                    throw new IllegalStateException(e);
                }
            }
        }
        return null;
    }

    /** `value` as a JavaScript string. */
    private static String js(String value) {
        return "'" + (value == null ? "" : value.replace("\\", "\\\\").replace("'", "\\'")) + "'";
    }

    private void answer(Socket socket) {
        try (Socket closing = socket) {
            BufferedReader reader = new BufferedReader(new InputStreamReader(socket.getInputStream(),
                    StandardCharsets.ISO_8859_1));
            String first = reader.readLine();
            if (first == null) {
                return;
            }
            String[] parts = first.split(" ");
            String method = parts[0];
            String target = parts.length > 1 ? parts[1] : "/";
            int length = 0;
            for (String line; (line = reader.readLine()) != null && !line.isEmpty();) {
                if (line.toLowerCase(Locale.ROOT).startsWith("content-length:")) {
                    length = Integer.parseInt(line.substring(line.indexOf(':') + 1).trim());
                }
            }
            for (int got = 0; got < length && reader.read() >= 0; got++) {
                // the body, read and not used
            }
            int mark = target.indexOf('?');
            String path = mark >= 0 ? target.substring(0, mark) : target;
            String query = mark >= 0 ? target.substring(mark + 1) : null;
            String to = param(query, "to");
            switch (path) {
                case "/redirect":
                    send(socket, 302, "", "Location: " + (to.startsWith("/") ? mOrigin + to : to) + "\r\n");
                    break;
                case "/plain":
                    send(socket, 200, page(method.equals("POST") ? "post" : param(query, "n"), ""), null);
                    break;
                case "/go":
                    send(socket, 200, page("go", "later(() => { location.href = " + js(to) + "; stay(); });"),
                            null);
                    break;
                case "/click":
                    send(socket, 200, page("click", "later(() => { const a = document.createElement('a');"
                            + " a.href = " + js(to) + "; a.textContent = 'link'; document.body.appendChild(a);"
                            + " a.click(); stay(); });"), null);
                    break;
                case "/form":
                    send(socket, 200, page("form", "later(() => { const f = document.createElement('form');"
                            + " f.method = " + js(param(query, "method")) + "; f.action = '/plain';"
                            + " const i = document.createElement('input'); i.name = 'n';"
                            + " i.value = " + js(param(query, "method")) + "; f.appendChild(i);"
                            + " document.body.appendChild(f); f.submit(); });"), null);
                    break;
                case "/frames":
                    send(socket, 200, page("frames", "addEventListener('load', () => setTimeout(() =>"
                            + " nativeBridge.postMessage('frames'), 1000));")
                            .replace("<body>", "<body><iframe src=\"/plain?n=sub\"></iframe>"
                                    + "<iframe src=\"myapp://frame\"></iframe><iframe src=\"about:blank\"></iframe>"
                                    + "<iframe src=\"data:text/html,sub\"></iframe>"), null);
                    break;
                case "/reload":
                    send(socket, 200, page("reload", "later(() => {"
                            + " const entry = performance.getEntriesByType('navigation')[0];"
                            + " if (entry && entry.type === 'reload') nativeBridge.postMessage('reloaded');"
                            + " else location.reload(); });"), null);
                    break;
                case "/hash":
                    send(socket, 200, page("hash", "later(() => { location.hash = 'part'; setTimeout(() => {"
                            + " const a = document.createElement('a'); a.href = '#part2';"
                            + " document.body.appendChild(a); a.click(); setTimeout(() =>"
                            + " nativeBridge.postMessage('hash ' + location.hash), 500); }, 300); });"), null);
                    break;
                default:
                    send(socket, 404, "", null);
            }
        } catch (IOException | RuntimeException e) {
            // the client went away
        }
    }

    /** A page titled `title` whose script `script` runs, with two helpers: later (500 ms after load) and stay. */
    private static String page(String title, String script) {
        return "<!DOCTYPE html><html><head><title>" + title + "</title></head><body><script>\n"
                + "function later(f) { addEventListener('load', () => setTimeout(f, 500)); }\n"
                + "function stay() { setTimeout(() => nativeBridge.postMessage('stayed ' + location.href), 1500); }\n"
                + script + "\n</script></body></html>";
    }

    private static void send(Socket socket, int status, String body, String extra) throws IOException {
        byte[] bytes = body.getBytes(StandardCharsets.UTF_8);
        String reason = status == 200 ? "OK" : status == 302 ? "Found" : "Not Found";
        String head = "HTTP/1.1 " + status + " " + reason + "\r\nContent-Type: text/html\r\nContent-Length: "
                + bytes.length + "\r\nConnection: close\r\n" + (extra != null ? extra : "") + "\r\n";
        OutputStream out = socket.getOutputStream();
        out.write(head.getBytes(StandardCharsets.ISO_8859_1));
        out.write(bytes);
        out.flush();
    }
}
