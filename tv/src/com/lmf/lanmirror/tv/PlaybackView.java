package com.lmf.lanmirror.tv;

import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewConfiguration;
import android.widget.FrameLayout;
import android.widget.TextView;
import org.json.JSONException;
import org.json.JSONObject;
import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;

final class PlaybackView extends FrameLayout implements TvClient.Listener, AutoCloseable {
    private final MainActivity activity;
    private final FrameLayout picture;
    private final Cursor cursor;
    private final TextView message;
    private TvClient client;
    private boolean closed, playing;
    private int videoWidth, videoHeight, pressed;
    private final Runnable hold = () -> {
        int key = pressed;
        pressed = 0;
        if (key == KeyEvent.KEYCODE_BACK) disconnect();
        else if (key != 0 && playing) action(false, true);
    };

    PlaybackView(MainActivity activity, String host, int port, String pin, SharedPreferences prefs) {
        super(activity);
        this.activity = activity;
        setBackgroundColor(Color.BLACK);
        picture = new FrameLayout(activity);
        addView(picture, new LayoutParams(MATCH_PARENT, MATCH_PARENT, Gravity.CENTER));
        SurfaceView output = new SurfaceView(activity);
        picture.addView(output);
        cursor = new Cursor();
        picture.addView(cursor);
        message = new TextView(activity);
        message.setGravity(Gravity.CENTER);
        message.setBackgroundColor(Color.BLACK);
        message.setTextColor(Color.WHITE);
        message.setTextSize(20);
        message.setText("准备连接 …");
        addView(message);
        output.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder holder) {
                if (closed || client != null) return;
                client = new TvClient(host, port, pin, prefs, holder.getSurface(), PlaybackView.this);
                client.start();
            }
            @Override public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) { }
            @Override public void surfaceDestroyed(SurfaceHolder holder) {
                if (!closed) disconnect();
            }
        });
    }

    @Override public void status(String text) {
        activity.runOnUiThread(() -> {
            if (closed) return;
            playing = false;
            cancelPress();
            message.setText(text);
            message.setVisibility(VISIBLE);
        });
    }

    @Override public void video(int width, int height) {
        activity.runOnUiThread(() -> {
            if (closed) return;
            videoWidth = width;
            videoHeight = height;
            fit();
            playing = true;
            message.setVisibility(GONE);
        });
    }

    @Override public void ended(String text, boolean pairAgain) {
        activity.runOnUiThread(() -> {
            if (!closed) activity.leave(text, pairAgain);
        });
    }

    @Override protected void onSizeChanged(int width, int height, int oldWidth, int oldHeight) {
        super.onSizeChanged(width, height, oldWidth, oldHeight);
        fit();
    }

    private void fit() {
        if (videoWidth == 0 || getWidth() == 0 || getHeight() == 0) return;
        float scale = Math.min((float) getWidth() / videoWidth, (float) getHeight() / videoHeight);
        picture.setLayoutParams(new LayoutParams(Math.round(videoWidth * scale), Math.round(videoHeight * scale), Gravity.CENTER));
    }

    boolean handleKey(KeyEvent event) {
        int key = event.getKeyCode();
        boolean down = event.getAction() == KeyEvent.ACTION_DOWN;
        switch (key) {
            case KeyEvent.KEYCODE_DPAD_UP:
            case KeyEvent.KEYCODE_DPAD_DOWN:
            case KeyEvent.KEYCODE_DPAD_LEFT:
            case KeyEvent.KEYCODE_DPAD_RIGHT:
                if (down && playing) cursor.move(key, event.getRepeatCount());
                return true;
            case KeyEvent.KEYCODE_MENU:
                if (down && event.getRepeatCount() == 0) disconnect();
                return true;
            case KeyEvent.KEYCODE_DPAD_CENTER:
            case KeyEvent.KEYCODE_ENTER:
            case KeyEvent.KEYCODE_NUMPAD_ENTER:
            case KeyEvent.KEYCODE_BUTTON_A:
            case KeyEvent.KEYCODE_BACK:
                if (down && event.getRepeatCount() == 0) {
                    cancelPress();
                    if (!playing) {
                        if (key == KeyEvent.KEYCODE_BACK) disconnect();
                    } else {
                        pressed = key;
                        postDelayed(hold, ViewConfiguration.getLongPressTimeout());
                    }
                } else if (event.getAction() == KeyEvent.ACTION_UP && key == pressed) {
                    cancelPress();
                    if (playing && !event.isCanceled()) action(key == KeyEvent.KEYCODE_BACK, false);
                }
                return true;
            default: return false;
        }
    }

    private void action(boolean back, boolean longPress) {
        try {
            JSONObject action = new JSONObject();
            if (back) action.put("action", "global").put("name", "back");
            else {
                action.put("action", longPress ? "long_press" : "tap");
                action.put("x", cursor.horizontal).put("y", cursor.vertical);
                if (longPress) action.put("durationMs", 600);
            }
            client.control(action);
        } catch (JSONException invalidPosition) {
            throw new IllegalStateException(invalidPosition);
        }
    }

    private void cancelPress() {
        removeCallbacks(hold);
        pressed = 0;
    }

    private void disconnect() { activity.leave("投屏已断开", false); }

    @Override public void close() {
        closed = true;
        cancelPress();
        if (client != null) client.disconnect();
    }

    private final class Cursor extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final float density = getResources().getDisplayMetrics().density;
        private float horizontal = 0.5f, vertical = 0.5f;

        Cursor() { super(PlaybackView.this.getContext()); }

        void move(int key, int repeats) {
            if (getWidth() == 0 || getHeight() == 0) return;
            float step = density * (repeats < 5 ? 5 : repeats < 15 ? 11 : 20);
            if (key == KeyEvent.KEYCODE_DPAD_UP) vertical -= step / getHeight();
            if (key == KeyEvent.KEYCODE_DPAD_DOWN) vertical += step / getHeight();
            if (key == KeyEvent.KEYCODE_DPAD_LEFT) horizontal -= step / getWidth();
            if (key == KeyEvent.KEYCODE_DPAD_RIGHT) horizontal += step / getWidth();
            horizontal = Math.max(0, Math.min(1, horizontal));
            vertical = Math.max(0, Math.min(1, vertical));
            invalidate();
        }

        @Override protected void onDraw(Canvas canvas) {
            float centerX = horizontal * getWidth(), centerY = vertical * getHeight();
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(4 * density);
            paint.setColor(0xd0000000);
            canvas.drawCircle(centerX, centerY, 8 * density, paint);
            paint.setStrokeWidth(2 * density);
            paint.setColor(Color.WHITE);
            canvas.drawCircle(centerX, centerY, 8 * density, paint);
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0xff00eac5);
            canvas.drawCircle(centerX, centerY, 3 * density, paint);
        }
    }
}
