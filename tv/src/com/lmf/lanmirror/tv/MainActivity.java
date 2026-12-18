package com.lmf.lanmirror.tv;

import android.app.Activity;
import android.content.SharedPreferences;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.InetAddresses;
import android.net.nsd.NsdManager;
import android.os.Bundle;
import android.text.InputFilter;
import android.text.InputType;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.View;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.util.LinkedHashMap;
import java.util.Map;
import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;

public final class MainActivity extends Activity implements Discovery.Listener {
    private static final int ACCENT = 0xff54e3c6, MUTED = 0xffb3c5db, WHITE = 0xfff4f9ff;
    private static final int PORT = 27183;
    private final Map<String, Button> devices = new LinkedHashMap<>();
    private SharedPreferences prefs;
    private FrameLayout root;
    private LinearLayout home, rows;
    private TextView empty, status;
    private Button refresh, connect;
    private EditText address, code;
    private Discovery discovery;
    private PlaybackView playback;
    private String selectedHost;
    private int selectedPort;
    private boolean visible;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        prefs = getSharedPreferences("devices", MODE_PRIVATE);
        root = new FrameLayout(this);
        root.setBackgroundColor(0xff0b192b);
        setContentView(root);
        buildHome();
    }

    @SuppressWarnings("deprecation")
    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused);
        if (focused) root.setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY);
    }

    private void buildHome() {
        home = column();
        home.setPadding(dp(48), dp(28), dp(48), dp(22));
        root.addView(home);
        LinearLayout header = new LinearLayout(this);
        header.setGravity(Gravity.CENTER_VERTICAL);
        ImageView icon = new ImageView(this);
        icon.setImageResource(R.drawable.icon);
        header.addView(icon, dp(52), dp(52));
        TextView title = label("  LanMirror TV", 28, WHITE);
        title.setTypeface(Typeface.DEFAULT_BOLD);
        header.addView(title, new LinearLayout.LayoutParams(0, WRAP_CONTENT, 1));
        header.addView(label("在同一局域网的手机上开启投屏", 16, MUTED));
        home.addView(header);

        LinearLayout panels = new LinearLayout(this);
        panels.setPadding(0, dp(20), 0, dp(12));
        home.addView(panels, new LinearLayout.LayoutParams(MATCH_PARENT, 0, 1));
        LinearLayout nearby = column();
        nearby.setPadding(0, 0, dp(28), 0);
        panels.addView(nearby, new LinearLayout.LayoutParams(0, MATCH_PARENT, 1.15f));
        nearby.addView(label("附近的手机", 20, ACCENT));
        ScrollView scroll = new ScrollView(this);
        scroll.setFocusable(false);
        rows = column();
        scroll.addView(rows);
        nearby.addView(scroll, new LinearLayout.LayoutParams(MATCH_PARENT, 0, 1));
        empty = label("正在搜索设备 …", 17, MUTED);
        empty.setPadding(dp(12), dp(24), 0, 0);
        rows.addView(empty);
        refresh = button("重新搜索");
        refresh.setOnClickListener(view -> discover());
        addField(nearby, refresh, 48);

        LinearLayout manual = column();
        panels.addView(manual, new LinearLayout.LayoutParams(0, MATCH_PARENT, 1));
        manual.addView(label("手动连接", 20, ACCENT));
        address = input("手机 IP 地址", InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        address.setText(prefs.getString("lastHost", ""));
        address.setImeOptions(EditorInfo.IME_ACTION_NEXT);
        addField(manual, address, 54);
        code = input("6 位配对码 · 已配对可留空", InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_VARIATION_PASSWORD);
        code.setFilters(new InputFilter[] { new InputFilter.LengthFilter(6) });
        code.setImeOptions(EditorInfo.IME_ACTION_DONE);
        code.setSaveEnabled(false);
        addField(manual, code, 54);
        connect = button("连接手机");
        connect.setOnClickListener(view -> connectManual());
        addField(manual, connect, 54);
        address.setOnEditorActionListener((view, action, event) -> {
            if (action != EditorInfo.IME_ACTION_NEXT) return false;
            keyboard(code);
            return true;
        });
        code.setOnEditorActionListener((view, action, event) -> {
            if (action != EditorInfo.IME_ACTION_DONE) return false;
            connectManual();
            return true;
        });
        status = label("上下选择手机，按 OK 连接  ·  也可向右手动输入", 16, MUTED);
        home.addView(status);
        home.addView(label("投屏时：方向键移动光标  ·  OK 点击 / 长按  ·  返回控制手机  ·  长按返回断开", 15, MUTED));
        refresh.requestFocus();
    }

    private void discover() {
        stopDiscovery();
        for (Button row : devices.values()) rows.removeView(row);
        devices.clear();
        empty.setText("正在搜索设备 …");
        empty.setVisibility(View.VISIBLE);
        discovery = new Discovery(getSystemService(NsdManager.class), this);
        discovery.start();
    }

    private void stopDiscovery() {
        if (discovery != null) discovery.stop();
        discovery = null;
    }

    @Override public void found(String name, String host, int port) {
        empty.setVisibility(View.GONE);
        Button row = devices.get(name);
        if (row == null) {
            row = button("");
            row.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
            row.setMaxLines(2);
            devices.put(name, row);
            addField(rows, row, 68);
        }
        boolean saved = prefs.contains(TvClient.tokenKey(host, port));
        row.setText(name + (saved ? "   ·   已配对" : "") + "\n" + host);
        row.setOnClickListener(view -> {
            selectedHost = host;
            selectedPort = port;
            address.setText(host);
            code.setText("");
            if (prefs.contains(TvClient.tokenKey(host, port))) play(host, port, "");
            else askCode("请输入手机显示的 6 位配对码");
        });
        if (devices.size() == 1 && refresh.hasFocus()) row.requestFocus();
    }

    @Override public void lost(String name) {
        Button row = devices.remove(name);
        if (row == null) return;
        boolean focused = row.hasFocus();
        rows.removeView(row);
        if (devices.isEmpty()) empty.setVisibility(View.VISIBLE);
        if (focused) (devices.isEmpty() ? refresh : devices.values().iterator().next()).requestFocus();
    }

    @Override public void unavailable() {
        empty.setText("未能发现设备，请手动连接或重新搜索");
    }

    private void askCode(String message) {
        status.setText(message);
        code.setText("");
        keyboard(code);
    }

    private void connectManual() {
        String host = address.getText().toString().trim();
        if (!host.equals(selectedHost) && !InetAddresses.isNumericAddress(host)) {
            status.setText("请输入手机显示的 IP 地址");
            keyboard(address);
            return;
        }
        int port = host.equals(selectedHost) ? selectedPort : PORT;
        String pin = code.getText().toString();
        if (!(pin.isEmpty() && prefs.contains(TvClient.tokenKey(host, port))) && !pin.matches("[0-9]{6}")) {
            askCode("请输入完整的 6 位配对码");
            return;
        }
        play(host, port, pin);
    }

    private void play(String host, int port, String pin) {
        if (playback != null) return;
        getSystemService(InputMethodManager.class).hideSoftInputFromWindow(root.getWindowToken(), 0);
        stopDiscovery();
        code.setText("");
        home.setVisibility(View.GONE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        playback = new PlaybackView(this, host, port, pin, prefs);
        root.addView(playback);
    }

    void leave(String message, boolean pairAgain) {
        if (playback == null) return;
        PlaybackView previous = playback;
        playback = null;
        previous.close();
        root.removeView(previous);
        getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        home.setVisibility(View.VISIBLE);
        status.setText(message);
        connect.requestFocus();
        if (visible) {
            discover();
            if (pairAgain) askCode(message);
        }
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event) {
        if (playback != null && playback.handleKey(event)) return true;
        return super.dispatchKeyEvent(event);
    }

    @Override protected void onStart() {
        super.onStart();
        visible = true;
        discover();
    }

    @Override protected void onStop() {
        visible = false;
        stopDiscovery();
        leave("投屏已断开", false);
        super.onStop();
    }

    private void keyboard(EditText field) {
        field.requestFocus();
        field.setSelection(field.length());
        field.post(() -> getSystemService(InputMethodManager.class).showSoftInput(field, InputMethodManager.SHOW_IMPLICIT));
    }

    private EditText input(String hint, int type) {
        EditText field = new EditText(this);
        field.setHint(hint);
        field.setHintTextColor(MUTED);
        field.setSingleLine(true);
        field.setInputType(type);
        field.setOnClickListener(view -> keyboard(field));
        style(field);
        return field;
    }

    private Button button(String text) {
        Button button = new Button(this);
        button.setText(text);
        button.setAllCaps(false);
        style(button);
        return button;
    }

    private void style(TextView view) {
        StateListDrawable backgrounds = new StateListDrawable();
        for (boolean focused : new boolean[] { true, false }) {
            GradientDrawable shape = new GradientDrawable();
            shape.setCornerRadius(dp(10));
            shape.setColor(focused ? 0xff16535a : 0xff192d44);
            shape.setStroke(dp(2), focused ? ACCENT : 0xff29435c);
            backgrounds.addState(focused ? new int[] { android.R.attr.state_focused } : new int[0], shape);
        }
        view.setBackground(backgrounds);
        view.setPadding(dp(16), 0, dp(16), 0);
        view.setTextColor(WHITE);
        view.setTextSize(17);
        view.setFocusable(true);
    }

    private void addField(LinearLayout parent, View field, int height) {
        LinearLayout.LayoutParams layout = new LinearLayout.LayoutParams(MATCH_PARENT, dp(height));
        layout.topMargin = dp(12);
        parent.addView(field, layout);
    }

    private LinearLayout column() {
        LinearLayout column = new LinearLayout(this);
        column.setOrientation(LinearLayout.VERTICAL);
        return column;
    }

    private TextView label(String text, int size, int color) {
        TextView label = new TextView(this);
        label.setText(text);
        label.setTextSize(size);
        label.setTextColor(color);
        return label;
    }

    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }
}
