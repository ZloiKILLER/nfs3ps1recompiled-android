package dev.nfs3ps1.port;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.RectF;
import android.os.Build;
import android.util.SparseIntArray;
import android.view.DisplayCutout;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;

/** The PS1's pad on the screen. In the game what is held goes there as the pad's bits; in the editor the buttons are moved. */
final class TouchPadView extends View
{
    /** What the owner wants to know. */
    interface Listener
    {
        /** The game: other buttons are held. */
        default void held(int bits) {}
        /** The game: the pause button was let go. */
        default void pause() {}
        /** The editor: another control is chosen, or none. */
        default void chosen(TouchLayout.Control control) {}
    }

    private static final int UP = 0x0010, RIGHT = 0x0020, DOWN = 0x0040, LEFT = 0x0080;
    /* What a finger does, from where it came down. It stays with the D-pad wherever it slides; between the others it may slide. */
    private static final int ON_BUTTONS = 0, ON_DPAD = 1, ON_PAUSE = 2;
    /** How far from its middle a control still answers, in halves of its size. */
    private static final float REACH = 1.35f;

    private final TouchLayout race = new TouchLayout(false), menu = new TouchLayout(true);
    /** The one that is up. */
    TouchLayout layout = menu;
    private final Listener listener;
    private final boolean editing;
    private final SharedPreferences preferences;
    private int size, opacity;
    private boolean enabled;
    private int insetLeft, insetRight;
    private final SparseIntArray fingers = new SparseIntArray();
    private int mask;
    private boolean hidden;
    private TouchLayout.Control chosen;
    private View panel;
    private float grabX, grabY;                 // from the finger to the middle of what it moves
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path = new Path();

    TouchPadView(Context context, boolean editing, Listener listener)
    {
        super(context);
        this.editing = editing;
        this.listener = listener;
        preferences = GamePreferences.get(context);
        setFocusable(false);        // the keys stay with SDL's surface
        readSettings();
    }

    void readSettings()
    {
        size = GamePreferences.touchSize(preferences);
        opacity = GamePreferences.touchOpacity(preferences);
        enabled = editing || preferences.getBoolean(GamePreferences.TOUCH, true) && Device.touches(getContext());
        race.read(preferences);
        menu.read(preferences);
        place();
        setWillNotDraw(hidden || !enabled);
    }

    /* With nothing up, the whole window has nothing to show, and Android need not lay it over the game's picture at each refresh. But it only leaves
       it out if the view says that it does not draw. */
    private void hide(boolean hide)
    {
        hidden = hide;
        setWillNotDraw(hidden || !enabled);
        invalidate();
    }

    void setRacing(boolean racing)
    {
        if (layout == (racing ? race : menu))
            return;
        releaseAll();               // a finger that is down would hold what comes under it
        layout = racing ? race : menu;
        invalidate();
    }

    void hideForGamepad()
    {
        if (hidden || !enabled)
            return;
        releaseAll();
        hide(true);
    }

    void releaseAll()
    {
        fingers.clear();
        send(0);
    }

    private void send(int now)
    {
        if (now == mask)
            return;
        mask = now;
        listener.held(now & 0xFFFF);
        invalidate();
    }

    @Override
    public WindowInsets onApplyWindowInsets(WindowInsets insets)
    {
        if (Build.VERSION.SDK_INT >= 28)
        {
            DisplayCutout cutout = insets.getDisplayCutout();
            insetLeft = cutout == null ? 0 : cutout.getSafeInsetLeft();
            insetRight = cutout == null ? 0 : cutout.getSafeInsetRight();
            place();
        }
        return insets;
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldW, int oldH)
    {
        releaseAll();
        place();
    }

    private void place()
    {
        race.place(getWidth(), getHeight(), insetLeft, insetRight, size);
        menu.place(getWidth(), getHeight(), insetLeft, insetRight, size);
        invalidate();
    }

    // ---- the editor -----------------------------------------------------------

    void choose(TouchLayout.Control control)
    {
        chosen = control;
        invalidate();
    }

    void resizeChosen(int percent)
    {
        if (chosen == null)
            return;
        chosen.size = percent;
        changed();
    }

    void showChosen(boolean shown)
    {
        if (chosen == null)
            return;
        chosen.shown = shown;
        changed();
    }

    void resetLayout()
    {
        for (TouchLayout.Control c : layout.all)
            c.reset();
        changed();
    }

    /** The editor's panel, which lies over this view and has the same parent. */
    void setPanel(View panel)
    {
        this.panel = panel;
    }

    private void changed()
    {
        layout.write(preferences);
        place();
    }

    private boolean onEditorTouch(MotionEvent event)
    {
        switch (event.getActionMasked())
        {
        case MotionEvent.ACTION_DOWN:
            chosen = layout.at(event.getX(), event.getY(), true, REACH);
            if (chosen != null)
            {
                grabX = chosen.box.centerX() - event.getX();
                grabY = chosen.box.centerY() - event.getY();
            }
            listener.chosen(chosen);
            invalidate();
            break;
        case MotionEvent.ACTION_MOVE:
            if (chosen == null)
                break;
            float x = event.getX() + grabX, y = event.getY() + grabY;
            // a tap that trembles only chooses
            if (chosen.x < 0 && Math.hypot(x - chosen.box.centerX(), y - chosen.box.centerY()) < layout.unit * 0.015f)
                break;
            // not under the editor's panel, where it could not be taken again
            if (panel != null && Math.abs(x - (panel.getLeft() + panel.getRight()) / 2f) < panel.getWidth() / 2f
                && Math.abs(y - (panel.getTop() + panel.getBottom()) / 2f) < panel.getHeight() / 2f)
                break;
            layout.move(chosen, x, y);
            place();
            break;
        case MotionEvent.ACTION_UP:
        case MotionEvent.ACTION_CANCEL:
            if (chosen != null)
                changed();
            break;
        default:
            break;
        }
        return true;
    }

    // ---- the game -------------------------------------------------------------

    @Override
    public boolean onTouchEvent(MotionEvent event)
    {
        if (editing)
            return onEditorTouch(event);
        if (!enabled)
            return true;
        int action = event.getActionMasked();
        int index = event.getActionIndex();
        if (hidden)
        {
            // The first touch only brings the buttons back.
            if (action == MotionEvent.ACTION_DOWN)
                hide(false);
            return true;
        }
        if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_POINTER_DOWN)
        {
            if (action == MotionEvent.ACTION_DOWN)
            {
                fingers.clear();
                requestUnbufferedDispatch(event);       // a slide on the D-pad at once, not with the next refresh
            }
            TouchLayout.Control on = layout.at(event.getX(index), event.getY(index), false, REACH);
            fingers.put(event.getPointerId(index), on == layout.dpad ? ON_DPAD : on == layout.pause ? ON_PAUSE : ON_BUTTONS);
        }
        boolean lifting = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP;
        boolean pause = false;
        if (action == MotionEvent.ACTION_CANCEL)
            fingers.clear();
        else if (lifting)
        {
            pause = fingers.get(event.getPointerId(index), ON_BUTTONS) == ON_PAUSE
                && layout.at(event.getX(index), event.getY(index), false, REACH) == layout.pause;
            fingers.delete(event.getPointerId(index));
        }
        int now = 0;
        for (int i = 0; i < event.getPointerCount(); i++)
        {
            int at = fingers.indexOfKey(event.getPointerId(i));
            // A finger that only brought the buttons back, or was let go at a focus loss, presses nothing.
            if (at < 0)
                continue;
            float x = event.getX(i), y = event.getY(i);
            int on = fingers.valueAt(at);
            if (on == ON_DPAD)
                now |= direction(x, y);
            else
            {
                TouchLayout.Control control = layout.at(x, y, false, REACH);
                if (control != null && control != layout.dpad && (control == layout.pause) == (on == ON_PAUSE))
                    now |= control.bit;
            }
        }
        send(now);
        if (pause)
            listener.pause();
        return true;
    }

    /* Eight ways: a direction is in if the finger is within 67.5 degrees of it, so two are in on a diagonal. */
    private int direction(float x, float y)
    {
        float dx = x - layout.dpad.box.centerX(), dy = y - layout.dpad.box.centerY();
        float distance = (float)Math.hypot(dx, dy);
        if (distance < layout.dpad.box.width() * 0.11f)
            return 0;
        float edge = distance * 0.383f;
        int bits = 0;
        if (dx > edge) bits |= RIGHT;
        if (dx < -edge) bits |= LEFT;
        if (dy > edge) bits |= DOWN;
        if (dy < -edge) bits |= UP;
        return bits;
    }

    // ---- the picture ----------------------------------------------------------

    @Override
    protected void onDraw(Canvas canvas)
    {
        if (hidden || !enabled)
            return;
        for (TouchLayout.Control c : layout.all)
        {
            if (!c.shown && !editing)
                continue;
            draw(canvas, c);
            if (c == chosen)
            {
                paint.setStyle(Paint.Style.STROKE);
                paint.setStrokeWidth(0.008f * layout.unit);
                paint.setColor(0xFFE9CF4E);     // GameColors.Gold
                float gap = 0.012f * layout.unit;
                canvas.drawRoundRect(c.box.left - gap, c.box.top - gap, c.box.right + gap, c.box.bottom + gap, gap * 2, gap * 2, paint);
            }
        }
    }

    private void draw(Canvas canvas, TouchLayout.Control c)
    {
        RectF box = c.box;
        float x = box.centerX(), y = box.centerY(), radius = box.width() / 2f;
        shown = c.shown;
        if (c == layout.dpad)
        {
            // a cross of two bars, an arrow at each end
            float arm = radius * 0.36f;
            shade(false);
            path.reset();
            path.addRect(x - arm, y - radius, x + arm, y + radius, Path.Direction.CW);
            path.addRect(x - radius, y - arm, x + radius, y + arm, Path.Direction.CW);
            canvas.drawPath(path, paint);
            arrow(canvas, UP, 0, -1);
            arrow(canvas, RIGHT, 1, 0);
            arrow(canvas, DOWN, 0, 1);
            arrow(canvas, LEFT, -1, 0);
            return;
        }
        shade((mask & c.bit) != 0);
        float round = Math.min(box.width(), box.height()) / 2f;
        canvas.drawRoundRect(box, round, round, paint);
        float s = box.width() * 0.22f;
        line(box.width() * 0.078f);
        if (c == layout.cross)
        {
            canvas.drawLine(x - s, y - s, x + s, y + s, paint);
            canvas.drawLine(x - s, y + s, x + s, y - s, paint);
        }
        else if (c == layout.circle)
            canvas.drawCircle(x, y, s * 1.15f, paint);
        else if (c == layout.square)
            canvas.drawRect(x - s, y - s, x + s, y + s, paint);
        else if (c == layout.triangle)
        {
            path.reset();
            path.moveTo(x, y - s * 1.25f);
            path.lineTo(x + s * 1.2f, y + s * 0.85f);
            path.lineTo(x - s * 1.2f, y + s * 0.85f);
            path.close();
            canvas.drawPath(path, paint);
        }
        else if (c == layout.pause)
        {
            canvas.drawLine(x - s * 0.6f, y - s, x - s * 0.6f, y + s, paint);
            canvas.drawLine(x + s * 0.6f, y - s, x + s * 0.6f, y + s, paint);
        }
        else
            label(canvas, box, c.id.toUpperCase(java.util.Locale.ROOT), box.height() * (c.id.length() > 2 ? 0.44f : 0.5f));
    }

    private boolean shown;                      // the control being drawn; one that is not shown in the game is faint in the editor

    private int seen(int colour)
    {
        int alpha = Math.min(255, (colour >>> 24) * opacity / GamePreferences.TOUCH_OPACITY_USUAL);
        return (shown ? alpha : alpha / 4) << 24 | (colour & 0xFFFFFF);
    }

    private void shade(boolean pressed)
    {
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(seen(pressed ? 0x99FFFFFF : 0x40FFFFFF));
    }

    private void line(float width)
    {
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeWidth(width);
        paint.setColor(seen(0xB0FFFFFF));
    }

    private void arrow(Canvas canvas, int bit, int dx, int dy)
    {
        float x = layout.dpad.box.centerX(), y = layout.dpad.box.centerY(), radius = layout.dpad.box.width() / 2f;
        float tip = radius * 0.88f, base = radius * 0.60f, half = radius * 0.20f;
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(seen((mask & bit) != 0 ? 0xFFFFFFFF : 0x80FFFFFF));
        path.reset();
        path.moveTo(x + dx * tip, y + dy * tip);
        path.lineTo(x + dx * base + dy * half, y + dy * base + dx * half);
        path.lineTo(x + dx * base - dy * half, y + dy * base - dx * half);
        path.close();
        canvas.drawPath(path, paint);
    }

    private void label(Canvas canvas, RectF box, String text, float height)
    {
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(seen(0xB0FFFFFF));
        paint.setTextSize(height);
        paint.setTextAlign(Paint.Align.CENTER);
        canvas.drawText(text, box.centerX(), box.centerY() - (paint.ascent() + paint.descent()) / 2f, paint);
    }
}
