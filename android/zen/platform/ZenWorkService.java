package zen.platform;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.IBinder;
import android.os.PowerManager;

/**
 * The foreground service behind background_work(): it keeps the process in front for the system while the program in it
 * works, with a wake lock and a Wi-Fi lock. The work itself is main()'s.
 *
 * A service asked for with startForegroundService must call startForeground before it may stop, so work turned off
 * before onStartCommand ran is only noted there and the service ends itself. The state is under the class lock: it is
 * changed from main()'s thread and from the UI thread.
 */
public class ZenWorkService extends Service {
    private static final String CHANNEL = "zen.work";
    private static final int NOTIFICATION = 1;

    private static boolean on;               // what the program reads
    private static boolean starting;         // asked for, onStartCommand not yet run
    private static ZenWorkService service;   // in the foreground
    private static String title = "", text = "";

    private PowerManager.WakeLock wake;
    private WifiManager.WifiLock wifi;

    // False when Android refuses: started from the background, or the manifest has no such service.
    static synchronized boolean work(Context context, boolean want, String newTitle, String newText) {
        if (!want) {
            on = false;
            if (service != null) service.end();
            return true;
        }
        title = newTitle;
        text = newText;
        if (service != null) {
            service.getSystemService(NotificationManager.class).notify(NOTIFICATION, service.notification());
        } else if (!starting) {
            try {
                ComponentName name = context.startForegroundService(new Intent(context, ZenWorkService.class));
                if (name == null) return false;
            } catch (IllegalStateException | SecurityException refused) {
                return false;
            }
            starting = true;
        }
        on = true;
        return true;
    }

    static synchronized boolean isOn() {
        return on;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        synchronized (ZenWorkService.class) {
            starting = false;
            try {
                NotificationChannel channel =
                        new NotificationChannel(CHANNEL, "Background work", NotificationManager.IMPORTANCE_LOW);
                getSystemService(NotificationManager.class).createNotificationChannel(channel);
                if (Build.VERSION.SDK_INT >= 29)
                    startForeground(NOTIFICATION, notification(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
                else
                    startForeground(NOTIFICATION, notification());
            } catch (IllegalStateException | SecurityException refused) {
                // the time of dataSync services used up, among others
                on = false;
                stopSelf();
                return START_NOT_STICKY;
            }
            service = this;
            if (on) lock();
            else end();
        }
        return START_NOT_STICKY;
    }

    private Notification notification() {
        Intent open = new Intent(this, ZenActivity.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP
                        | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        return new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_notify_sync)
                .setContentTitle(title)
                .setContentText(text)
                .setContentIntent(PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE))
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .build();
    }

    private void lock() {
        if (wake == null) {
            wake = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "zen:work");
            wake.setReferenceCounted(false);
        }
        wake.acquire();
        WifiManager manager = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
        if (wifi == null && manager != null) {
            wifi = manager.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "zen:work");
            wifi.setReferenceCounted(false);
        }
        if (wifi != null) wifi.acquire();
    }

    private void unlock() {
        if (wake != null && wake.isHeld()) wake.release();
        if (wifi != null && wifi.isHeld()) wifi.release();
    }

    // Under the class lock.
    private void end() {
        on = false;
        service = null;
        unlock();
        stopForeground(STOP_FOREGROUND_REMOVE);
        stopSelf();
    }

    // Swiped away from the recent apps.
    @Override
    public void onTaskRemoved(Intent root) {
        synchronized (ZenWorkService.class) {
            on = false;
            if (service == this) end();
        }
    }

    // Android 15: the time of dataSync services is over; the service has a few seconds to stop. No @Override: an
    // android.jar older than 35 does not have the method, and the app must still compile against it.
    public void onTimeout(int startId, int type) {
        synchronized (ZenWorkService.class) {
            end();
        }
    }

    @Override
    public void onDestroy() {
        synchronized (ZenWorkService.class) {
            if (service == this) {
                on = false;
                service = null;
            }
            unlock();
        }
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
