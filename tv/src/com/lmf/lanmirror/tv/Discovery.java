package com.lmf.lanmirror.tv;

import android.net.nsd.NsdManager;
import android.net.nsd.NsdServiceInfo;
import android.os.Handler;
import android.os.Looper;
import java.net.InetAddress;
import java.util.ArrayDeque;
import java.util.HashMap;
import java.util.Map;

@SuppressWarnings("deprecation")
final class Discovery implements NsdManager.DiscoveryListener {
    interface Listener {
        void found(String name, String host, int port);
        void lost(String name);
        void unavailable();
    }

    private final NsdManager manager;
    private final Listener listener;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Map<String, NsdServiceInfo> active = new HashMap<>();
    private final ArrayDeque<NsdServiceInfo> pending = new ArrayDeque<>();
    private boolean closed, resolving;

    Discovery(NsdManager manager, Listener listener) {
        this.manager = manager;
        this.listener = listener;
    }

    void start() {
        try { manager.discoverServices("_lanmirror._tcp.", NsdManager.PROTOCOL_DNS_SD, this); }
        catch (RuntimeException error) { listener.unavailable(); }
    }

    void stop() {
        closed = true;
        try { manager.stopServiceDiscovery(this); } catch (RuntimeException ignored) { }
    }

    @Override public void onServiceFound(NsdServiceInfo service) {
        main.post(() -> {
            if (closed) return;
            active.put(service.getServiceName(), service);
            pending.add(service);
            resolveNext();
        });
    }

    @Override public void onServiceLost(NsdServiceInfo service) {
        main.post(() -> {
            if (closed) return;
            String name = service.getServiceName();
            active.remove(name);
            listener.lost(name);
        });
    }

    private void resolveNext() {
        if (closed || resolving || pending.isEmpty()) return;
        NsdServiceInfo service = pending.remove();
        String name = service.getServiceName();
        resolving = true;
        NsdManager.ResolveListener callback = new NsdManager.ResolveListener() {
            @Override public void onResolveFailed(NsdServiceInfo ignored, int error) {
                main.post(() -> {
                    resolving = false;
                    if (!closed && active.get(name) == service) listener.unavailable();
                    resolveNext();
                });
            }

            @Override public void onServiceResolved(NsdServiceInfo result) {
                main.post(() -> {
                    resolving = false;
                    InetAddress address = result.getHost();
                    if (!closed && active.get(name) == service && address != null && result.getPort() > 0) {
                        listener.found(name, address.getHostAddress(), result.getPort());
                    }
                    resolveNext();
                });
            }
        };
        try { manager.resolveService(service, callback); }
        catch (RuntimeException error) { callback.onResolveFailed(service, 0); }
    }

    @Override public void onStartDiscoveryFailed(String type, int error) {
        main.post(() -> { if (!closed) listener.unavailable(); });
    }
    @Override public void onDiscoveryStarted(String type) { }
    @Override public void onDiscoveryStopped(String type) { }
    @Override public void onStopDiscoveryFailed(String type, int error) { }
}
