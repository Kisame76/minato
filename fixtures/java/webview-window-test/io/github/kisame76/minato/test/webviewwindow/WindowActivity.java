package io.github.kisame76.minato.test.webviewwindow;

import android.app.Activity;
import android.graphics.Bitmap;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.Message;
import android.util.Log;
import android.webkit.DownloadListener;
import android.webkit.JavascriptInterface;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceRequest;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;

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

/**
 * When a page opens a new window (WebChromeClient.onCreateWindow with WebView.WebViewTransport, onCloseWindow) and when
 * it starts a download (DownloadListener), with pages the app serves itself over http on 127.0.0.1 (origin A), so that
 * no network is needed. Each round loads a page of A whose script opens a window (window.open, or a link of target
 * _blank it clicks) or follows a link to a file, and logs the WebView's calls: with the defaults (no multiple windows,
 * no windows the script opens by itself), with windows the script may open, with multiple windows, where the app
 * gives the page a WebView of its own (whose page then closes itself) or refuses it; downloads of an attachment and of
 * a type the WebView cannot show, the app's own load of a file, and a file without a listener. Its page reports what
 * window.open gave it. It ends with "done". The origin is written A.
 */
public class WindowActivity extends Activity {
    private static final String TAG = "webview-window-test";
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
    private FrameLayout mRoot;
    private WebView mView;
    private WebView mPopup;
    private int mRound;
    /** The URL whose onPageFinished (of the WebView or of its popup) ends the round, else null. */
    private String mEndUrl;
    /** Whether a message of the page ends the round. */
    private boolean mEndByPage;
    /** Whether onCreateWindow gives the page a WebView. */
    private boolean mCreate;

    private void log(String line) {
        Log.i(TAG, "round " + mRound + " " + line);
    }

    private String named(String url) {
        return url == null ? "null" : url.replace(mOrigin, "A");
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

    /** A client that logs, for the WebView ("") or its popup ("popup "). */
    private final class Client extends WebViewClient {
        private final String mWho;

        Client(String who) {
            mWho = who;
        }

        @Override
        public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            log(mWho + "override " + named(request.getUrl().toString()) + " gesture " + yes(request.hasGesture()));
            return false;
        }

        @Override
        public void onPageStarted(WebView view, String url, Bitmap favicon) {
            log(mWho + "started " + named(url));
        }

        @Override
        public void onPageFinished(WebView view, String url) {
            log(mWho + "finished " + named(url));
            if (mEndUrl != null && mEndUrl.equals(url)) {
                end();
            }
        }
    }

    private final class Chrome extends WebChromeClient {
        private final String mWho;

        Chrome(String who) {
            mWho = who;
        }

        @Override
        public boolean onCreateWindow(WebView view, boolean isDialog, boolean isUserGesture, Message resultMsg) {
            log(mWho + "createWindow dialog " + yes(isDialog) + " gesture " + yes(isUserGesture)
                    + " transport " + yes(resultMsg != null && resultMsg.obj instanceof WebView.WebViewTransport)
                    + (mCreate ? ", created" : ", refused"));
            if (!mCreate) {
                return false;
            }
            closePopup();
            mPopup = view("popup ");
            mRoot.addView(mPopup);
            ((WebView.WebViewTransport) resultMsg.obj).setWebView(mPopup);
            resultMsg.sendToTarget();
            return true;
        }

        @Override
        public void onCloseWindow(WebView window) {
            log(mWho + "closeWindow " + (window == mPopup ? "popup" : window == mView ? "view" : "other"));
            if (window == mPopup) {
                closePopup();
            }
        }
    }

    private final DownloadListener mDownloads = (url, userAgent, contentDisposition, mimetype, contentLength) ->
            log("download " + named(url) + " agent " + yes(userAgent != null && !userAgent.isEmpty())
                    + " disposition " + contentDisposition + " type " + mimetype + " length " + contentLength);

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
        mRoot = new FrameLayout(this);
        mView = view("");
        mRoot.addView(mView);
        setContentView(mRoot);
        next();
    }

    private WebView view(String who) {
        WebView view = new WebView(this);
        view.getSettings().setJavaScriptEnabled(true);
        view.addJavascriptInterface(new Bridge(), "nativeBridge");
        view.setWebViewClient(new Client(who));
        view.setWebChromeClient(new Chrome(who));
        return view;
    }

    private void closePopup() {
        if (mPopup != null) {
            mRoot.removeView(mPopup);
            mPopup.destroy();
            mPopup = null;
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

    /** The round ends at onPageFinished of `url`, or at a message of the page, whichever comes first. */
    private void endAt(String url) {
        mEndUrl = url;
        mEndByPage = true;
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
            case 1:  // the defaults: a link of target _blank that the script clicks
                endAt(a + "/plain?n=1");
                mView.loadUrl(a + "/blank?to=" + q("/plain?n=1"));
                break;
            case 2:  // the defaults: window.open
                endAt(a + "/plain?n=2");
                mView.loadUrl(a + "/open?to=" + q("/plain?n=2"));
                break;
            case 3:  // windows the script may open by itself, without multiple windows
                mView.getSettings().setJavaScriptCanOpenWindowsAutomatically(true);
                endAt(a + "/plain?n=3");
                mView.loadUrl(a + "/open?to=" + q("/plain?n=3"));
                break;
            case 4:  // multiple windows: the app gives the page a WebView, whose page loads there
                mView.getSettings().setSupportMultipleWindows(true);
                mCreate = true;
                endByPage();
                mView.loadUrl(a + "/open?to=" + q("/plain?n=4"));
                break;
            case 5:  // the new window's page closes itself
                endByPage();
                mView.loadUrl(a + "/open?to=" + q("/close"));
                break;
            case 6:  // the app refuses the window
                mCreate = false;
                endByPage();
                mView.loadUrl(a + "/open?to=" + q("/plain?n=6"));
                break;
            case 7:  // multiple windows: a link of target _blank
                mCreate = true;
                endByPage();
                mView.loadUrl(a + "/blank?to=" + q("/plain?n=7"));
                break;
            case 8:  // a link to an attachment, with a listener
                closePopup();
                mView.setDownloadListener(mDownloads);
                endByPage();
                mView.loadUrl(a + "/link?to=" + q("/file"));
                break;
            case 9:  // a link to a type the WebView cannot show
                endByPage();
                mView.loadUrl(a + "/link?to=" + q("/odd"));
                break;
            case 10:  // the app's own load of an attachment
                quiet(2000);
                mView.loadUrl(a + "/file");
                break;
            case 11:  // no listener: the link leads nowhere
                mView.setDownloadListener(null);
                endByPage();
                mView.loadUrl(a + "/link?to=" + q("/file"));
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
            String target = parts.length > 1 ? parts[1] : "/";
            for (String line; (line = reader.readLine()) != null && !line.isEmpty();) {
                // the headers, read and not used
            }
            int mark = target.indexOf('?');
            String path = mark >= 0 ? target.substring(0, mark) : target;
            String query = mark >= 0 ? target.substring(mark + 1) : null;
            String to = param(query, "to");
            switch (path) {
                case "/plain":
                    send(socket, 200, "text/html", page(param(query, "n"), ""), null);
                    break;
                case "/blank":
                    send(socket, 200, "text/html", page("blank", "later(() => { const a = document.createElement('a');"
                            + " a.href = " + js(to) + "; a.target = '_blank'; a.textContent = 'link';"
                            + " document.body.appendChild(a); a.click(); stay(); });"), null);
                    break;
                case "/open":
                    send(socket, 200, "text/html", page("open", "later(() => { const w = window.open(" + js(to)
                            + "); setTimeout(() => nativeBridge.postMessage('open gave ' + (w ? 'a window' : 'null')"
                            + " + ', closed ' + (w ? w.closed : '-') + ', at ' + location.href), 1500); });"), null);
                    break;
                case "/close":
                    send(socket, 200, "text/html", page("close", "later(() => window.close());"), null);
                    break;
                case "/link":
                    send(socket, 200, "text/html", page("link", "later(() => { const a = document.createElement('a');"
                            + " a.href = " + js(to) + "; a.textContent = 'link'; document.body.appendChild(a);"
                            + " a.click(); stay(); });"), null);
                    break;
                case "/file":
                    send(socket, 200, "application/octet-stream", "0123456789abcdef",
                            "Content-Disposition: attachment; filename=\"minato.bin\"\r\n");
                    break;
                case "/odd":
                    send(socket, 200, "application/x-minato-odd", "0123456789abcdef", null);
                    break;
                default:
                    send(socket, 404, "text/html", "", null);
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

    private static void send(Socket socket, int status, String type, String body, String extra) throws IOException {
        byte[] bytes = body.getBytes(StandardCharsets.UTF_8);
        String reason = status == 200 ? "OK" : "Not Found";
        String head = "HTTP/1.1 " + status + " " + reason + "\r\nContent-Type: " + type + "\r\nContent-Length: "
                + bytes.length + "\r\nConnection: close\r\n" + (extra != null ? extra : "") + "\r\n";
        OutputStream out = socket.getOutputStream();
        out.write(head.getBytes(StandardCharsets.ISO_8859_1));
        out.write(bytes);
        out.flush();
    }
}
