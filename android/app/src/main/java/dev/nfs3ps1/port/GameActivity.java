package dev.nfs3ps1.port;

import android.app.AlertDialog;
import android.content.Context;
import android.hardware.display.DisplayManager;
import android.hardware.input.InputManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.Log;
import android.view.Display;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.RelativeLayout;

import org.libsdl.app.SDLActivity;
import org.libsdl.app.SDLSurface;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** The game: SDL's activity with the on-screen buttons over its surface. The rest is native (runtime/android_main.cpp). */
public final class GameActivity extends SDLActivity
{
    /** The buttons held on the screen, as the PS1 pad's bits. */
    static native void nativeSetButtons(int mask);
    /** The game stands while the pause's window is open. */
    private static native void nativeSetPaused(boolean paused);
    /** Android has lost an input device: SDL looks at once whether it was a gamepad. */
    private static native void nativeDeviceGone();

    private static final int START = 0x0008, CROSS = 0x4000, TRIANGLE = 0x1000;

    /** ms, of a press of a remote. */
    private static final int SHORTEST = 80;

    private TouchPadView touchPad;
    private AlertDialog pause;
    /** The settings of the buttons on the screen, over the standing game; opened from the pause. */
    private TouchEditor editor;
    private boolean racing;
    /** SDL's window with a message is up: the game cannot go on and has nothing left to pause. */
    private boolean stopped;
    /** The buttons held on the screen and on a TV's remote. */
    private int touched, remote;
    /** SELECT and START of a gamepad, held together for a second, open the pause: a TV has no button on its screen for it. */
    private boolean selectHeld, startHeld;
    /** The game does not get to know of the START that is held now. */
    private boolean startKept;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private final Runnable openPause = () -> openPause(false);

    @Override
    protected void attachBaseContext(Context context)
    {
        super.attachBaseContext(Language.wrap(context));
    }

    /** Each edition of the game is a program of its own, so a library of its own: CMakeLists.txt. SDL asks twice. */
    @Override
    protected String[] getLibraries()
    {
        if (libraries == null)
        {
            String serial = GameImage.serial(this);
            libraries = new String[] {"SDL3", serial.equals("SLES-01154") ? "main_europe" : serial.equals("SLPS-01593") ? "main_japan" : "main"};
        }
        return libraries;
    }
    private String[] libraries;

    @Override
    protected String[] getArguments()
    {
        List<String> list = new ArrayList<>(Arrays.asList(GamePreferences.arguments(this)));
        for (String text : Texts.of(this))
        {
            list.add("--text");
            list.add(text);
        }
        list.add("--note");
        list.add(screenNote());
        return list.toArray(new String[0]);
    }

    /** The screen's refresh rate now, and the one that the chosen rate of pictures wants, 0 for any; in Hz. The native side asks, on any thread. */
    static float refresh() { return refresh; }
    static float wantedRefresh() { return wantedRefresh; }
    private static volatile float refresh, wantedRefresh;

    /** The screen has fallen below the rate that was asked for: the window asks once more. Also from the native side, on any thread. */
    static float askAgain()
    {
        if (SDLActivity.getContext() instanceof GameActivity)
        {
            GameActivity game = (GameActivity) SDLActivity.getContext();
            game.runOnUiThread(() ->
            {
                game.askXiaomi();
                game.wantMode(0);           // the same wish again would be no news to Android
                game.handler.postDelayed(() -> game.wantMode(game.wantedMode), 100);
            });
        }
        return wantedRefresh;
    }
    private int wantedMode;

    private void wantMode(int id)
    {
        WindowManager.LayoutParams attributes = getWindow().getAttributes();
        attributes.preferredDisplayModeId = id;
        getWindow().setAttributes(attributes);
    }

    private final DisplayManager.DisplayListener screens = new DisplayManager.DisplayListener()
    {
        @Override public void onDisplayAdded(int id) {}
        @Override public void onDisplayRemoved(int id) {}
        @Override public void onDisplayChanged(int id) { readRefresh(); }
    };

    /* Only those that go: SDL reads a pad once, and one that has just come may not have all its parts yet. */
    private final InputManager.InputDeviceListener devices = new InputManager.InputDeviceListener()
    {
        @Override public void onInputDeviceAdded(int id) {}
        @Override public void onInputDeviceChanged(int id) {}
        @Override public void onInputDeviceRemoved(int id)
        {
            selectHeld = startHeld = false;     // it may be too late to tell whose keys Android lets go, and the menus would get no START from then on
            if (!mBrokenLibraries)
                nativeDeviceGone();
        }
    };

    @SuppressWarnings("deprecation")    // the newer way asks for Android 11
    private Display screen() { return getWindowManager().getDefaultDisplay(); }

    private void readRefresh() { refresh = screen().getRefreshRate(); }

    /** Many phones keep a game at 60 Hz unless it names the mode of the screen that it wants. */
    private void askForRefresh()
    {
        int rate = GamePreferences.rate(GamePreferences.get(this));
        Display.Mode now = screen().getMode(), best = null;
        for (Display.Mode mode : screen().getSupportedModes())
        {
            if (mode.getPhysicalWidth() != now.getPhysicalWidth() || mode.getPhysicalHeight() != now.getPhysicalHeight())
                continue;
            if (ScreenRate.better(rate, mode.getRefreshRate(), best == null ? 0 : best.getRefreshRate()))
                best = mode;
        }
        readRefresh();
        if (best == null || !ScreenRate.asked(rate, now.getRefreshRate()))
            return;
        wantedRefresh = best.getRefreshRate();
        wantedMode = best.getModeId();
        wantMode(wantedMode);
    }

    private int xiaomiRate() { return XiaomiScreen.rate(XiaomiScreen.made(Build.MANUFACTURER, Build.BRAND), wantedRefresh); }
    private String xiaomiRefused;

    private void askXiaomi()
    {
        int rate = xiaomiRate();
        if (rate == 0)
            return;
        String refused = XiaomiScreen.ask(this, rate);
        if (refused != null && xiaomiRefused == null)
            Log.w("nfs3ps1", "PowerKeeper was not asked: " + refused);
        xiaomiRefused = refused;
    }

    private final Runnable keepAsking = new Runnable()
    {
        @Override public void run()
        {
            askXiaomi();
            handler.removeCallbacks(this);
            if (xiaomiRate() > 0)
                handler.postDelayed(this, XiaomiScreen.AGAIN);
        }
    };

    /** For game.log: what the screen can do, what it was asked for and what the phone's own settings say, as far as they can be read. */
    private String screenNote()
    {
        StringBuilder note = new StringBuilder("the phone: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL).append(", Android ")
            .append(Build.VERSION.RELEASE).append("; the screen's rates:");
        for (Display.Mode mode : screen().getSupportedModes())
            note.append(' ').append(Math.round(mode.getRefreshRate()));
        note.append(", now ").append(Math.round(refresh)).append(", wanted ").append(wantedRefresh > 0 ? "" + Math.round(wantedRefresh) : "any");
        if (xiaomiRate() > 0)
            note.append("; PowerKeeper ").append(xiaomiRefused == null ? "asked for " + xiaomiRate() : "not asked: " + xiaomiRefused);
        for (String name : new String[] {"user_refresh_rate", "miui_refresh_rate", "peak_refresh_rate", "min_refresh_rate"})
        {
            String set = null;
            try
            {
                set = Settings.System.getString(getContentResolver(), name);
                if (set == null)
                    set = Settings.Secure.getString(getContentResolver(), name);
            }
            catch (RuntimeException refused)
            {
                // Android does not show it to applications
            }
            if (set != null)
                note.append("; ").append(name).append(' ').append(set);
        }
        return note.toString();
    }

    @Override
    protected void onResume()
    {
        super.onResume();
        keepAsking.run();
    }

    @Override
    protected void onStart()
    {
        super.onStart();
        getSystemService(DisplayManager.class).registerDisplayListener(screens, handler);
        getSystemService(InputManager.class).registerInputDeviceListener(devices, handler);
        readRefresh();
    }

    @Override
    protected void onStop()
    {
        getSystemService(DisplayManager.class).unregisterDisplayListener(screens);
        getSystemService(InputManager.class).unregisterInputDeviceListener(devices);
        super.onStop();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState)
    {
        askForRefresh();
        askXiaomi();
        super.onCreate(savedInstanceState);
        // mLayout is not there if SDL could not load its libraries; it has said so itself.
        if (mLayout == null || mBrokenLibraries)
            return;
        touchPad = new TouchPadView(this, false, new TouchPadView.Listener()
        {
            @Override public void held(int bits)
            {
                touched = bits;
                nativeSetButtons(touched | remote);
            }
            @Override public void pause() { openPause(false); }
        });
        mLayout.addView(touchPad, new RelativeLayout.LayoutParams(
            RelativeLayout.LayoutParams.MATCH_PARENT, RelativeLayout.LayoutParams.MATCH_PARENT));
        GameKeepAlive.start(this);
    }

    @Override
    protected SDLSurface createSDLSurface(Context context)
    {
        SDLSurface surface = new GameSurface(context);
        // A pad's press leaves touch mode, and the system would draw a highlight round the whole window.
        if (Build.VERSION.SDK_INT >= 26)
            surface.setDefaultFocusHighlightEnabled(false);
        return surface;
    }

    /* Android holds back a stick's movement till the next refresh, up to 16 ms, unless it is asked not to. Asked any sooner than here, the window
     * itself would not get to know of it. */
    @Override
    public void onAttachedToWindow()
    {
        super.onAttachedToWindow();
        if (Build.VERSION.SDK_INT >= 30 && mSurface != null)
            mSurface.requestUnbufferedDispatch(InputDevice.SOURCE_CLASS_JOYSTICK);
    }

    /* SDL's surface has a protected constructor. */
    private static final class GameSurface extends SDLSurface
    {
        GameSurface(Context context) { super(context); }
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent event)
    {
        int key = event.getKeyCode();
        if (editor != null)
        {
            if (key != KeyEvent.KEYCODE_BACK)
                return super.dispatchKeyEvent(event);
            if (event.getAction() == KeyEvent.ACTION_UP && !event.isCanceled())
                closeEditor();
            return true;
        }
        boolean gamepad = GamepadSlots.isGamepad(event.getDevice()), down = event.getAction() == KeyEvent.ACTION_DOWN;
        // Back of the phone or of a remote, not of a gamepad: that one is a button of the game.
        if (key == KeyEvent.KEYCODE_BACK && touchPad != null && !gamepad)
        {
            if (event.getAction() == KeyEvent.ACTION_UP && !event.isCanceled())
                openPause(event.getDevice() != null && event.getDevice().supportsSource(InputDevice.SOURCE_DPAD));
            return true;
        }
        int bits = gamepad ? 0 : remoteButton(key);
        if (touchPad != null && bits != 0)
        {
            touchPad.hideForGamepad();
            // Some remotes let go at once, sooner than the game looks at its pad.
            long held = event.getEventTime() - event.getDownTime();
            if (!down && held < SHORTEST)
                handler.postDelayed(() -> setRemote(bits, false), SHORTEST - held);
            else
                setRemote(bits, down);
            return true;
        }
        if (gamepad && (key == KeyEvent.KEYCODE_BUTTON_SELECT || key == KeyEvent.KEYCODE_BUTTON_START))
        {
            if (key == KeyEvent.KEYCODE_BUTTON_SELECT)
                selectHeld = down;
            else
                startHeld = down;
            if (!selectHeld || !startHeld)
                handler.removeCallbacks(openPause);
            else if (event.getRepeatCount() == 0)
                handler.postDelayed(openPause, 1000);
        }
        boolean dpad = key >= KeyEvent.KEYCODE_DPAD_UP && key <= KeyEvent.KEYCODE_DPAD_CENTER;
        if (touchPad != null && (dpad || KeyEvent.isGamepadButton(key)) && gamepad)
            touchPad.hideForGamepad();
        // START after SELECT is meant for the pause, and the menus would go on by it. In a race the game may have it: its own pause stops the car
        // while both thumbs are on these two.
        if (gamepad && key == KeyEvent.KEYCODE_BUTTON_START && (startKept || down && selectHeld && !racing))
        {
            startKept = down;       // its repeats too, and the letting go
            return true;
        }
        return super.dispatchKeyEvent(event);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent event)
    {
        if (event.isFromSource(InputDevice.SOURCE_JOYSTICK) && event.getActionMasked() == MotionEvent.ACTION_CANCEL)
        {
            // Another window takes the focus and Android tells no more of the stick. SDL listens to moves only and would keep the stick and the
            // triggers where they are till the pad has news, also after they were let go: to SDL it is a move to their rest.
            MotionEvent rest = MotionEvent.obtain(event.getDownTime(), event.getEventTime(), MotionEvent.ACTION_MOVE, 0, 0, 0, 0, 0, 1, 1, event.getDeviceId(), 0);
            rest.setSource(event.getSource());
            boolean taken = super.dispatchGenericMotionEvent(rest);
            rest.recycle();
            return taken;
        }
        if (touchPad != null && event.isFromSource(InputDevice.SOURCE_JOYSTICK) && GamepadSlots.isGamepad(event.getDevice()) && pushed(event))
            touchPad.hideForGamepad();
        return super.dispatchGenericMotionEvent(event);
    }

    private void setRemote(int bits, boolean down)
    {
        remote = down ? remote | bits : remote & ~bits;
        nativeSetButtons(touched | remote);
    }

    /* The keys of a TV's remote, or the arrows of a keyboard, as the pad's; 0 for others. */
    private static int remoteButton(int key)
    {
        switch (key)
        {
        case KeyEvent.KEYCODE_DPAD_UP: return 0x0010;
        case KeyEvent.KEYCODE_DPAD_RIGHT: return 0x0020;
        case KeyEvent.KEYCODE_DPAD_DOWN: return 0x0040;
        case KeyEvent.KEYCODE_DPAD_LEFT: return 0x0080;
        case KeyEvent.KEYCODE_DPAD_CENTER: return CROSS;
        case KeyEvent.KEYCODE_MENU:
        case KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE: return START;
        default: return 0;
        }
    }

    private void releaseAll()
    {
        remote = 0;
        selectHeld = startHeld = startKept = false;
        handler.removeCallbacks(openPause);
        if (touchPad != null)
            touchPad.releaseAll();
        if (!mBrokenLibraries)
            nativeSetButtons(touched);
    }

    /* A remote has one button to go back with, and it opens this: so the way back in the game's own menus is in here too. */
    private void openPause(boolean byRemote)
    {
        if (pause != null || editor != null || stopped || isFinishing() || touchPad == null)
            return;
        releaseAll();
        nativeSetPaused(true);
        AlertDialog.Builder window = new AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert);
        if (Device.touches(this))
            window.setNeutralButton(R.string.pause_touch, (dialog, which) -> openEditor());
        else if (byRemote && !racing)
            window.setNeutralButton(R.string.pause_menu_back, (dialog, which) ->
            {
                handler.postDelayed(() -> nativeSetButtons(touched | remote | TRIANGLE), 100);
                handler.postDelayed(() -> nativeSetButtons(touched | remote), 250);
            });
        pause = window
            .setTitle(R.string.pause_title)
            .setMessage(R.string.pause_note)
            .setPositiveButton(R.string.pause_back, null)
            .setNegativeButton(R.string.pause_leave, (dialog, which) -> finish())
            .setOnDismissListener(dialog ->
            {
                pause = null;
                if (!isFinishing() && editor == null)
                    nativeSetPaused(false);
            })
            .show();
    }

    private void openEditor()
    {
        editor = new TouchEditor(this, !racing, this::closeEditor);
        editor.setBackgroundColor(0x80000000);
        touchPad.setVisibility(View.INVISIBLE);
        mLayout.addView(editor, new RelativeLayout.LayoutParams(
            RelativeLayout.LayoutParams.MATCH_PARENT, RelativeLayout.LayoutParams.MATCH_PARENT));
        editor.requestApplyInsets();            // the cutout's
    }

    /* Back to the pause's window: the game does not go on before the player says so. */
    private void closeEditor()
    {
        mLayout.removeView(editor);
        editor = null;
        touchPad.readSettings();
        touchPad.setVisibility(View.VISIBLE);
        openPause(false);
    }

    /* A stick, a trigger or the hat moved far enough to be meant: sticks at rest drift. */
    private static boolean pushed(MotionEvent event)
    {
        int[] axes = { MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ,
            MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y, MotionEvent.AXIS_LTRIGGER, MotionEvent.AXIS_RTRIGGER,
            MotionEvent.AXIS_BRAKE, MotionEvent.AXIS_GAS };
        for (int axis : axes)
            if (Math.abs(event.getAxisValue(axis)) > 0.5f)
                return true;
        return false;
    }

    /* Another window is in front, or the game is left: nobody steers now, so a race waits. SDL itself stops the game only once it is out of sight,
     * and lets it run on in the moment it is back. */
    @Override
    public void onWindowFocusChanged(boolean focus)
    {
        if (!focus && touchPad != null)
        {
            releaseAll();
            if (racing)
                openPause(false);
        }
        super.onWindowFocusChanged(focus);
    }

    /* The message is a window too, and no pause belongs over it. */
    @Override
    protected void messageboxCreateAndShow(Bundle args)
    {
        stopped = true;
        super.messageboxCreateAndShow(args);
    }

    @Override
    protected void onPause()
    {
        if (touchPad != null)
            releaseAll();
        handler.removeCallbacks(keepAsking);
        super.onPause();
    }

    /** From native code: a race is driven now, or not any more. */
    public void setRacing(boolean racing)
    {
        runOnUiThread(() ->
        {
            this.racing = racing;
            if (touchPad != null)
                touchPad.setRacing(racing);
            if (racing && !hasWindowFocus())        // it has begun under another window
                openPause(false);
        });
    }

    /** From native code: whether the device with this sum of its descriptor is a gamepad and not a TV's remote. */
    public boolean isGamepad(int sum)
    {
        for (GamepadSlots.Pad pad : GamepadSlots.attached())
            if (GamepadSlots.sum(pad.descriptor) == sum)
                return true;
        return false;
    }

    /** From native code, when the game cannot go on: back to the launcher. */
    public void gameOver()
    {
        runOnUiThread(this::finish);
    }

    @Override
    protected void onDestroy()
    {
        handler.removeCallbacksAndMessages(null);
        if (pause != null)
            pause.dismiss();
        GameKeepAlive.stop(this);
        super.onDestroy();
        /* SDL and the game keep static state and cannot start a second time in one process: the process ends with the
         * activity, whatever ended it. It is the game's own (":game"), so the launcher stays. */
        System.exit(0);
    }
}
