package dev.nfs3ps1.port;

import android.app.ActivityManager;
import android.app.UiModeManager;
import android.content.Context;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Point;
import android.hardware.display.DisplayManager;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLSurface;
import android.opengl.GLES20;
import android.view.Display;

import java.util.regex.Pattern;

/** What kind of thing this runs on. */
final class Device
{
    private Device() {}

    static boolean television(Context context)
    {
        UiModeManager mode = (UiModeManager) context.getSystemService(Context.UI_MODE_SERVICE);
        return mode != null && mode.getCurrentModeType() == Configuration.UI_MODE_TYPE_TELEVISION
            || context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_LEANBACK);
    }

    static boolean touches(Context context)
    {
        return context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_TOUCHSCREEN);
    }

    /** The resolution that suits the screen and the graphics chip, as GamePreferences.SCALE counts it. */
    @SuppressWarnings("deprecation")    // the newer way asks for Android 11
    static int scale(Context context)
    {
        Point size = new Point();
        context.getSystemService(DisplayManager.class).getDisplay(Display.DEFAULT_DISPLAY).getRealSize(size);
        return scale(Math.min(size.x, size.y), weak(context));
    }

    /** More than 720 lines are left to the player: the picture gains little by them, and each step costs the chip a lot. */
    static int scale(int lines, boolean weak)
    {
        return Math.max(1, Math.min(weak ? 2 : 3, Math.round(lines / 240f)));
    }

    /** Nothing tells how fast the graphics chip is. A television's is slow, and so are those that come with little memory (phones sold with 4 GB
     * tell of 3.5 and more). */
    private static boolean weak(Context context)
    {
        ActivityManager activities = context.getSystemService(ActivityManager.class);
        ActivityManager.MemoryInfo memory = new ActivityManager.MemoryInfo();
        activities.getMemoryInfo(memory);
        return television(context) || activities.isLowRamDevice() || memory.totalMem < 3L << 30
            || weakChip(activities.getDeviceConfigurationInfo().reqGlEsVersion, chip());
    }

    private static final Pattern WEAK = Pattern.compile("Mali-(4|T|G31\\b)|PowerVR.*\\bGE\\d|Adreno\\D*([1-4]\\d\\d|50[0-5])\\b");

    /** gles: 0x30001 for OpenGL ES 3.1, which came to phones in 2014; name: what the chip's driver calls it. */
    static boolean weakChip(int gles, String name)
    {
        return gles < 0x30001 || WEAK.matcher(name).find();
    }

    private static volatile String chip;

    /** What the driver calls the graphics chip, "" if it does not say. Only a context tells it. */
    private static String chip()
    {
        if (chip != null)
            return chip;
        String name = null;
        EGLDisplay display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        EGLConfig[] config = new EGLConfig[1];
        int[] out = new int[2], wanted = {EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT, EGL14.EGL_NONE};
        if (EGL14.eglInitialize(display, out, 0, out, 1) && EGL14.eglChooseConfig(display, wanted, 0, config, 0, 1, out, 0) && out[0] > 0)
        {
            EGLContext context = EGL14.eglCreateContext(display, config[0], EGL14.EGL_NO_CONTEXT, new int[] {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE}, 0);
            EGLSurface surface = EGL14.eglCreatePbufferSurface(display, config[0], new int[] {EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE}, 0);
            if (EGL14.eglMakeCurrent(display, surface, surface, context))
                name = GLES20.glGetString(GLES20.GL_RENDERER);
            EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
            EGL14.eglDestroySurface(display, surface);
            EGL14.eglDestroyContext(display, context);
            EGL14.eglReleaseThread();           // the display stays: the launcher itself is drawn with it
        }
        return chip = name == null ? "" : name;
    }
}
