package io.harukaze.link;

import android.app.Application;

import com.google.android.material.color.DynamicColors;

/** Application entry point: enables Material You (Monet) dynamic colors on Android 12+. */
public final class HaruLinkApp extends Application {
    @Override
    public void onCreate() {
        super.onCreate();
        DynamicColors.applyToActivitiesIfAvailable(this);
    }
}
