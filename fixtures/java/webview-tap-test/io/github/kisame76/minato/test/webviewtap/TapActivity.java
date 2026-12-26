package io.github.kisame76.minato.test.webviewtap;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.webkit.JavascriptInterface;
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

/**
 * A link the user taps in a WebView, the case of a sign-in that ends with the app's own scheme: what
 * shouldOverrideUrlLoading's request says of a real touch, with a page the app serves itself over http on 127.0.0.1
 * (origin A). Each round shows one link over the whole window, logs "ready" and waits up to 60 s for one tap (on
 * Android's emulator the reference script taps the middle of the screen). Round 1: a client that takes the link of
 * the scheme myapp (true), after which the page stays. Round 2: a WebView without a client, whose tapped link of A
 * becomes an intent the activity is asked to start (logged; no browser starts). After each the activity says whether
 * it is still alive. It ends with "done".
 */
public class TapActivity extends Activity {
    private static final String TAG = "webview-tap-test";
    /** Browser.EXTRA_APPLICATION_ID. */
    private static final String APPLICATION_ID = "com.android.browser.application_id";
    /** How long a round waits for the tap and the page's end. */
    private static final long ROUND_TIMEOUT_MS = 60000;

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

    private void log(String line) {
        Log.i(TAG, "round " + mRound + " " + line);
    }

    private String named(String url) {
        return url == null ? "null" : url.replace(mOrigin, "A");
    }

    private static String yes(boolean value) {
        return value ? "yes" : "no";
    }

    public final class Bridge {
        @JavascriptInterface
        public void postMessage(String text) {
            mHandler.post(() -> {
                log("page " + named(text));
                if (text.startsWith("stayed ")) {
                    mHandler.removeCallbacks(mTimeout);
                    mHandler.postDelayed(mNext, 300);
                }
            });
        }
    }

    /** Round 1's client: logs the request and takes the scheme myapp. */
    private class Client extends WebViewClient {
        @Override
        public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
            String url = request.getUrl().toString();
            boolean take = url.startsWith("myapp:");
            log("override " + named(url) + " main " + yes(request.isForMainFrame()) + " redirect "
                    + yes(request.isRedirect()) + " gesture " + yes(request.hasGesture()) + " "
                    + request.getMethod() + " headers " + (request.getRequestHeaders() == null ? "null" : "set")
                    + (take ? ", taken" : ""));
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
        next();
    }

    /** The WebView without a client asks the activity to start the link: logged; no browser is started. */
    @Override
    public void startActivity(Intent intent) {
        startActivity(intent, null);
    }

    @Override
    public void startActivity(Intent intent, Bundle options) {
        String app = intent.getStringExtra(APPLICATION_ID);
        log("startActivity " + intent.getAction() + " " + named(intent.getDataString()) + " categories "
                + intent.getCategories() + " component " + intent.getComponent() + " app "
                + (getPackageName().equals(app) ? "this" : app));
    }

    private WebView view() {
        WebView view = new WebView(this);
        view.getSettings().setJavaScriptEnabled(true);
        view.addJavascriptInterface(new Bridge(), "nativeBridge");
        return view;
    }

    private void next() {
        mHandler.removeCallbacks(mTimeout);
        mHandler.removeCallbacks(mNext);
        if (mRound > 0) {
            log("alive " + yes(!isFinishing() && !isDestroyed()));
        }
        mRound++;
        WebView old = mView;
        switch (mRound) {
            case 1:  // a client takes the tapped link of the app's own scheme
                mView = view();
                mView.setWebViewClient(new Client());
                break;
            case 2:  // no client: the tapped link becomes an intent
                mView = view();
                break;
            default:
                Log.i(TAG, "done");
                return;
        }
        setContentView(mView);
        if (old != null) {
            old.destroy();
        }
        mHandler.postDelayed(mTimeout, ROUND_TIMEOUT_MS);
        String to = mRound == 1 ? "myapp://callback?code=tap" : "/plain?n=tap";
        try {
            mView.loadUrl(mOrigin + "/tap?to=" + URLEncoder.encode(to, "UTF-8"));
        } catch (UnsupportedEncodingException e) {
            throw new IllegalStateException(e);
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
            String body;
            switch (path) {
                case "/tap": {
                    String to = param(query, "to");
                    String href = to != null && to.startsWith("/") ? mOrigin + to : to;
                    body = "<!DOCTYPE html><html><head><title>tap</title>"
                            + "<meta name=\"viewport\" content=\"width=device-width\"></head><body style=\"margin:0\">"
                            + "<a id=\"link\" style=\"display:block;position:fixed;left:0;top:0;width:100vw;"
                            + "height:100vh;font-size:48px;text-align:center;line-height:100vh\">Tap here</a><script>\n"
                            + "const a = document.getElementById('link'); a.href = " + js(href) + ";\n"
                            + "a.addEventListener('click', () => setTimeout(() =>"
                            + " nativeBridge.postMessage('stayed ' + location.href), 1500));\n"
                            + "addEventListener('load', () =>"
                            + " setTimeout(() => nativeBridge.postMessage('ready'), 300));\n</script></body></html>";
                    break;
                }
                case "/plain":
                    body = "<!DOCTYPE html><html><head><title>plain</title></head><body>plain</body></html>";
                    break;
                default:
                    send(socket, 404, "", null);
                    return;
            }
            send(socket, 200, body, null);
        } catch (IOException e) {
            // the WebView went away
        }
    }

    private static void send(Socket socket, int status, String body, String extra) throws IOException {
        byte[] bytes = body.getBytes(StandardCharsets.UTF_8);
        String reason = status == 200 ? "OK" : "Not Found";
        String head = "HTTP/1.1 " + status + " " + reason + "\r\nContent-Type: text/html\r\nContent-Length: "
                + bytes.length + "\r\nConnection: close\r\n" + (extra != null ? extra : "") + "\r\n";
        OutputStream out = socket.getOutputStream();
        out.write(head.getBytes(StandardCharsets.ISO_8859_1));
        out.write(bytes);
        out.flush();
    }
}
