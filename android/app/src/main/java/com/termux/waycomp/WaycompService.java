package com.termux.waycomp;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Intent;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.os.IBinder;

import java.io.IOException;

public final class WaycompService extends Service {
    private static final String CHANNEL_ID = "termux_waycomp_host";
    private static final String ABSTRACT_SOCKET = "termux-waycomp-host";

    private volatile boolean running = true;
    private Thread acceptThread;

    @Override
    public void onCreate() {
        super.onCreate();
        NotificationChannel ch = new NotificationChannel(
                CHANNEL_ID, "Termux:Waycomp Display Host", NotificationManager.IMPORTANCE_LOW);
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm != null) nm.createNotificationChannel(ch);

        Notification notif = new Notification.Builder(this, CHANNEL_ID)
                .setContentTitle("Termux:Waycomp")
                .setContentText("Wayland hardware display host active")
                .build();
        startForeground(1, notif);

        acceptThread = new Thread(this::runSocketLoop, "WaycompIpcServer");
        acceptThread.start();
    }

    private void runSocketLoop() {
        try (LocalServerSocket server = new LocalServerSocket(ABSTRACT_SOCKET)) {
            while (running) {
                LocalSocket client = server.accept();
                int fd = client.getFileDescriptor().getInt$();
                nativeAttachIpcFd(fd);
                client.close();
            }
        } catch (IOException ignored) {
        }
    }

    @Override
    public void onDestroy() {
        running = false;
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    private native void nativeAttachIpcFd(int sockFd);
}
