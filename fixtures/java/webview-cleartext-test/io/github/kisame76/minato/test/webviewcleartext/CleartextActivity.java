package io.github.kisame76.minato.test.webviewcleartext;

import android.app.Activity;
import android.graphics.Bitmap;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.Log;
import android.webkit.JavascriptInterface;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;

import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Collections;
import java.util.HashMap;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;

/**
 * WebView under Android's cleartext policy and its mixed content modes (ADR-0079), with the app's own http server,
 * reached as 127.0.0.1 (written IP, which the network security config permits), as localhost (written LOCAL, which it
 * refuses) and at the device's own address on its network (written LAN, which it refuses too; the twin of target SDK
 * 27 permits all three). The loopback is never mixed content (a potentially trustworthy origin), so the mixed content
 * rounds load from LAN; without such an address they are left out. Each round loads one page and, once its
 * script has reported over addJavascriptInterface (or after 4 s for a page without one, 20 s at most), logs the page
 * callbacks it saw, the errors onReceivedError reported (main frame or not, code, description), its title and what
 * the page reported:
 *   1  http://LOCAL/page: a main frame the policy refuses;
 *   2  http://IP/page: a permitted page whose images, script, stylesheet, fetches and WebSockets go to IP and to LOCAL;
 *   3  http://IP/to-local: a permitted page that redirects to LOCAL;
 *   4  a page of the base URL https://secure.invalid/ (loadDataWithBaseURL) with an image, a script, a stylesheet, a
 *      fetch and an iframe of IP, under MIXED_CONTENT_NEVER_ALLOW;
 *   5-7  the same of LAN under MIXED_CONTENT_NEVER_ALLOW, COMPATIBILITY_MODE and ALWAYS_ALLOW;
 *   8-10  rounds 1 to 3 again in a second WebView, whose client overrides shouldInterceptRequest (it answers one
 *      path itself, null for the rest), as Chromium asks the app before it checks the policy;
 *   11  http://LOCAL/intercepted in that WebView, which shouldInterceptRequest answers itself.
 * It ends with the requests the server took (host and path) and "done". Chromium's favicon requests are left out.
 * The log's tag is the app's label, so that the twin logs under its own name.
 */
public class CleartextActivity extends Activity {
    private static String sTag = "webview-cleartext-test";
    private static final String PNG_BASE64 =
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==";
    private static final int[] MODES = {WebSettings.MIXED_CONTENT_NEVER_ALLOW,
            WebSettings.MIXED_CONTENT_COMPATIBILITY_MODE, WebSettings.MIXED_CONTENT_ALWAYS_ALLOW};
    private static final String[] MODE_NAMES = {"NEVER_ALLOW", "COMPATIBILITY_MODE", "ALWAYS_ALLOW"};

    private final Handler mHandler = new Handler(Looper.getMainLooper());
    private final Set<String> mServed = new TreeSet<>();
    private final Set<String> mEvents = new TreeSet<>();
    private ServerSocket mServer;
    private WebView mView;
    private int mRound;
    private String mPage = "-";
    private String mLan;
    private final Runnable mNext = this::next;

    private static void log(String line) {
        Log.i(sTag, line);
    }

    private String ip() {
        return "http://127.0.0.1:" + mServer.getLocalPort();
    }

    private String local() {
        return "http://localhost:" + mServer.getLocalPort();
    }

    private String lan() {
        return "http://" + mLan + ":" + mServer.getLocalPort();
    }

    /** A text with the server's origins written IP, LOCAL and LAN, and its port P. */
    private String named(String text) {
        if (text == null) {
            return "null";
        }
        String port = String.valueOf(mServer.getLocalPort());
        String named = text.replace(ip(), "IP").replace(local(), "LOCAL").replace("ws://127.0.0.1:" + port, "wsIP")
                .replace("ws://localhost:" + port, "wsLOCAL");
        if (mLan != null) {
            named = named.replace(lan(), "LAN").replace(mLan, "LAN");
        }
        return named.replace(port, "P");
    }

    /** The device's first IPv4 address that is up and not the loopback, or null. */
    private static String lanAddress() {
        try {
            for (NetworkInterface face : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                if (!face.isUp() || face.isLoopback()) {
                    continue;
                }
                for (InetAddress address : Collections.list(face.getInetAddresses())) {
                    if (address instanceof Inet4Address && !address.isLoopbackAddress()) {
                        return address.getHostAddress();
                    }
                }
            }
        } catch (IOException e) {
            return null;
        }
        return null;
    }

    private void event(String text) {
        synchronized (mEvents) {
            mEvents.add(named(text));
        }
    }

    public final class Bridge {
        @JavascriptInterface
        public void postMessage(String text) {
            mHandler.post(() -> {
                mPage = named(text);
                mHandler.removeCallbacks(mNext);
                mHandler.postDelayed(mNext, 500);
            });
        }
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        sTag = getPackageManager().getApplicationLabel(getApplicationInfo()).toString();
        mLan = lanAddress();
        try {
            mServer = mLan == null ? new ServerSocket(0, 50, InetAddress.getByName("127.0.0.1"))
                    : new ServerSocket(0, 50);
        } catch (IOException e) {
            log("no server: " + e.getClass().getSimpleName());
            return;
        }
        serve();
        log("target " + getApplicationInfo().targetSdkVersion + ", LAN address " + (mLan != null));
        mView = newView(new Client());
        next();
    }

    /** A WebView as the rounds' content, with JavaScript, the bridge and `client`. */
    private WebView newView(WebViewClient client) {
        WebView view = new WebView(this);
        setContentView(view);
        view.getSettings().setJavaScriptEnabled(true);
        view.addJavascriptInterface(new Bridge(), "nativeBridge");
        view.setWebViewClient(client);
        return view;
    }

    /** The page callbacks and errors as events. */
    private class Client extends WebViewClient {
        @Override
        public void onPageStarted(WebView view, String url, Bitmap favicon) {
            event("started " + url);
        }

        @Override
        public void onPageFinished(WebView view, String url) {
            event("finished " + url);
        }

        @Override
        public void onReceivedError(WebView view, WebResourceRequest request, WebResourceError error) {
            String url = request.getUrl().toString();
            if (!url.endsWith("/favicon.ico")) {
                event("error " + (request.isForMainFrame() ? "main " : "sub ") + url + " "
                        + error.getErrorCode() + " " + error.getDescription());
            }
        }
    }

    /** A client that answers /intercepted itself and leaves every other request to the network. */
    private final class Intercepting extends Client {
        @Override
        public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
            if (request.getUrl().getPath() != null && request.getUrl().getPath().equals("/intercepted")) {
                byte[] page = "<html><head><title>intercepted</title></head></html>".getBytes(StandardCharsets.UTF_8);
                return new WebResourceResponse("text/html", "utf-8", new ByteArrayInputStream(page));
            }
            return null;
        }
    }

    private void next() {
        if (mRound > 0) {
            synchronized (mEvents) {
                log("round " + mRound + " events " + mEvents);
                mEvents.clear();
            }
            mView.evaluateJavascript("document.title", title -> {
                log("round " + mRound + " title " + named(title) + ", page " + mPage);
                mPage = "-";
                load();
            });
        } else {
            load();
        }
    }

    private void load() {
        mRound++;
        switch (mRound) {
            case 1:
                mView.loadUrl(local() + "/page");
                break;
            case 2:
                mView.loadUrl(ip() + "/page");
                break;
            case 3:
                mView.loadUrl(ip() + "/to-local");
                break;
            case 4:
                mView.loadDataWithBaseURL("https://secure.invalid/", MIXED.replace("IP_ORIGIN", ip()), "text/html",
                        "utf-8", null);
                break;
            case 5:
            case 6:
            case 7:
                if (mLan == null) {
                    mRound = 7;
                    load();
                    return;
                }
                int mode = mRound - 5;
                mView.getSettings().setMixedContentMode(MODES[mode]);
                event("mode " + MODE_NAMES[mode] + " read back " + mView.getSettings().getMixedContentMode());
                mView.loadDataWithBaseURL("https://secure.invalid/", MIXED.replace("IP_ORIGIN", lan()), "text/html",
                        "utf-8", null);
                break;
            case 8:
                WebView first = mView;
                mView = newView(new Intercepting());
                first.destroy();
                mView.loadUrl(local() + "/page");
                break;
            case 9:
                mView.loadUrl(ip() + "/page");
                break;
            case 10:
                mView.loadUrl(ip() + "/to-local");
                break;
            case 11:
                mView.loadUrl(local() + "/intercepted");
                break;
            default:
                synchronized (mServed) {
                    log("served " + mServed);
                }
                log("done");
                return;
        }
        boolean reports = mRound == 2 || mRound >= 4 && mRound <= 7 || mRound == 9;
        mHandler.postDelayed(mNext, reports ? 20000 : 4000);
    }

    /** The server: each connection on a thread of its own, one request each. */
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

    private void answer(Socket socket) {
        try (Socket closing = socket) {
            BufferedReader reader = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.ISO_8859_1));
            String first = reader.readLine();
            if (first == null) {
                return;
            }
            String[] parts = first.split(" ");
            String path = parts.length > 1 ? parts[1] : "/";
            Map<String, String> headers = new HashMap<>();
            for (String line; (line = reader.readLine()) != null && !line.isEmpty();) {
                int colon = line.indexOf(':');
                if (colon > 0) {
                    headers.put(line.substring(0, colon).trim().toLowerCase(Locale.ROOT),
                            line.substring(colon + 1).trim());
                }
            }
            String plain = path.contains("?") ? path.substring(0, path.indexOf('?')) : path;
            String host = headers.getOrDefault("host", "-");
            if (!plain.equals("/favicon.ico")) {
                synchronized (mServed) {
                    String from = host.startsWith("localhost") ? "LOCAL" : host.startsWith("127.") ? "IP" : "LAN";
                    mServed.add(from + plain);
                }
            }
            switch (plain) {
                case "/page":
                    send(socket, 200, "text/html", PAGE.replace("IP_ORIGIN", ip()).replace("LOCAL_ORIGIN", local())
                            .replace("PORT", String.valueOf(mServer.getLocalPort())), null);
                    break;
                case "/page2":
                    send(socket, 200, "text/html", "<html><head><title>page2</title></head></html>", null);
                    break;
                case "/to-local":
                    send(socket, 302, "text/plain", "", "Location: " + local() + "/page2\r\n");
                    break;
                case "/data":
                    send(socket, 200, "text/plain", "data", "Access-Control-Allow-Origin: *\r\n");
                    break;
                case "/script.js":
                    send(socket, 200, "text/javascript", "window.scriptRan = (window.scriptRan || 0) + 1;", null);
                    break;
                case "/style.css":
                    send(socket, 200, "text/css", "body { color: rgb(1, 2, 3); }", null);
                    break;
                case "/frame":
                    send(socket, 200, "text/html", "<script>parent.postMessage('frame', '*');</script>", null);
                    break;
                case "/img.png":
                    sendBytes(socket, 200, "image/png", Base64.decode(PNG_BASE64, Base64.DEFAULT), null);
                    break;
                case "/ws":
                    MessageDigest sha = MessageDigest.getInstance("SHA-1");
                    String accept = Base64.encodeToString(sha.digest((headers.getOrDefault("sec-websocket-key", "")
                            + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").getBytes(StandardCharsets.ISO_8859_1)),
                            Base64.NO_WRAP);
                    OutputStream out = socket.getOutputStream();
                    out.write(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                            + "Sec-WebSocket-Accept: " + accept + "\r\n\r\n").getBytes(StandardCharsets.ISO_8859_1));
                    out.flush();
                    Thread.sleep(1000);
                    break;
                default:
                    send(socket, 404, "text/plain", "", null);
            }
        } catch (Exception e) {
            // the client went away
        }
    }

    private static void send(Socket socket, int status, String type, String body, String extra) throws IOException {
        sendBytes(socket, status, type, body.getBytes(StandardCharsets.UTF_8), extra);
    }

    private static void sendBytes(Socket socket, int status, String type, byte[] body, String extra)
            throws IOException {
        String reason = status == 200 ? "OK" : status == 302 ? "Found" : "Not Found";
        String head = "HTTP/1.1 " + status + " " + reason + "\r\nContent-Type: " + type + "\r\nContent-Length: "
                + body.length + "\r\nConnection: close\r\n" + (extra != null ? extra : "") + "\r\n";
        OutputStream out = socket.getOutputStream();
        out.write(head.getBytes(StandardCharsets.ISO_8859_1));
        out.write(body);
        out.flush();
    }

    /** The probes both pages share: each settles once, by its event or after 2 s as "none". */
    private static final String PROBES = "const out = [];\n"
            + "const settle = (name, start) => new Promise((done) => {\n"
            + "  let over = false;\n"
            + "  const end = (what) => { if (!over) { over = true; out.push(name + ' ' + what); done(); } };\n"
            + "  setTimeout(() => end('none'), 2000);\n"
            + "  start(end);\n"
            + "});\n"
            + "const image = (name, url) => settle(name, (end) => {\n"
            + "  const i = new Image(); i.onload = () => end('load'); i.onerror = () => end('error'); i.src = url;\n"
            + "});\n"
            + "const script = (name, url) => settle(name, (end) => {\n"
            + "  const s = document.createElement('script'); s.onload = () => end('load ' + (window.scriptRan || 0));\n"
            + "  s.onerror = () => end('error'); s.src = url; document.head.appendChild(s);\n"
            + "});\n"
            + "const style = (name, url) => settle(name, (end) => {\n"
            + "  const l = document.createElement('link'); l.rel = 'stylesheet'; l.onload = () => end('load');\n"
            + "  l.onerror = () => end('error'); l.href = url; document.head.appendChild(l);\n"
            + "});\n"
            + "const get = (name, url) => settle(name, (end) => {\n"
            + "  fetch(url).then((r) => r.text()).then((t) => end('got ' + t), (e) => end(e.name));\n"
            + "});\n"
            + "const socket = (name, url) => settle(name, (end) => {\n"
            + "  try { const w = new WebSocket(url); w.onopen = () => { end('open'); w.close(); };\n"
            + "    w.onerror = () => end('error'); } catch (e) { end(e.name); }\n"
            + "});\n"
            + "const frame = (name, url) => settle(name, (end) => {\n"
            + "  addEventListener('message', (e) => { if (e.data === 'frame') end('ran'); });\n"
            + "  const f = document.createElement('iframe'); f.src = url; document.body.appendChild(f);\n"
            + "});\n";

    private static final String PAGE = "<!DOCTYPE html><html><head><title>page</title></head><body><script>\n"
            + PROBES
            + "(async () => {\n"
            + "  await image('image IP', 'IP_ORIGIN/img.png');\n"
            + "  await image('image LOCAL', 'LOCAL_ORIGIN/img.png');\n"
            + "  await script('script LOCAL', 'LOCAL_ORIGIN/script.js');\n"
            + "  await style('style LOCAL', 'LOCAL_ORIGIN/style.css');\n"
            + "  await get('fetch IP', 'IP_ORIGIN/data');\n"
            + "  await get('fetch LOCAL', 'LOCAL_ORIGIN/data');\n"
            + "  await socket('ws IP', 'ws://127.0.0.1:PORT/ws');\n"
            + "  await socket('ws LOCAL', 'ws://localhost:PORT/ws');\n"
            + "  nativeBridge.postMessage(out.join(', '));\n"
            + "})();\n"
            + "</script></body></html>";

    private static final String MIXED = "<!DOCTYPE html><html><head><title>mixed</title></head><body><script>\n"
            + PROBES
            + "(async () => {\n"
            + "  out.push('secure ' + window.isSecureContext + ' at ' + location.protocol);\n"
            + "  await image('image', 'IP_ORIGIN/img.png');\n"
            + "  await script('script', 'IP_ORIGIN/script.js');\n"
            + "  await style('style', 'IP_ORIGIN/style.css');\n"
            + "  await get('fetch', 'IP_ORIGIN/data');\n"
            + "  await frame('iframe', 'IP_ORIGIN/frame');\n"
            + "  nativeBridge.postMessage(out.join(', '));\n"
            + "})();\n"
            + "</script></body></html>";
}
