package dev.nfs3ps1.port;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.os.Bundle;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.widget.FrameLayout;

/** The launcher's way to the buttons on the screen (TouchEditor). It has the whole screen, as the game has, so what is seen here is what the game will show. */
public final class TouchEditorActivity extends Activity
{
    /** Whether the menus' buttons are moved, not the race's. */
    static final String MENU = "menu";

    @Override
    protected void attachBaseContext(Context context)
    {
        super.attachBaseContext(Language.wrap(context));
    }

    @Override
    protected void onCreate(Bundle state)
    {
        super.onCreate(state);
        FrameLayout root = new FrameLayout(this);
        root.addView(new Picture(this));
        root.addView(new TouchEditor(this, getIntent().getBooleanExtra(MENU, false), this::finish));
        setContentView(root);
    }

    @Override
    public void onWindowFocusChanged(boolean focus)
    {
        super.onWindowFocusChanged(focus);
        if (!focus)
            return;
        // without the system's bars, as the game
        if (android.os.Build.VERSION.SDK_INT >= 30)
        {
            getWindow().setDecorFitsSystemWindows(false);
            WindowInsetsController bars = getWindow().getInsetsController();
            if (bars != null)
            {
                bars.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                bars.hide(WindowInsets.Type.systemBars());
            }
        }
        else
            getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    /** Where a 4:3 picture would be. */
    private static final class Picture extends View
    {
        private final Paint paint = new Paint();

        Picture(Context context) { super(context); }

        @Override
        protected void onDraw(Canvas canvas)
        {
            canvas.drawColor(0xFF000000);
            float w = Math.min(getWidth(), getHeight() * 4f / 3f);
            paint.setColor(0xFF1C1E3A);
            canvas.drawRect((getWidth() - w) / 2f, 0, (getWidth() + w) / 2f, getHeight(), paint);
        }
    }
}
