package dev.nfs3ps1.port;

import android.content.SharedPreferences;
import android.graphics.RectF;

/** Where the buttons on the screen are: the port's own places, and what the player has changed in the editor. There are two of them, one for
 * racing and one for the menus. */
final class TouchLayout
{
    /** What the pause button gives: not a button of the PS1's pad. */
    static final int PAUSE = 0x10000;
    /** The D-pad gives four, by where the finger is. */
    static final int DPAD = 0x00F0;

    /** Sizes of a single control, in percent of the size of all. */
    static final int LEAST = 50, MOST = 200;

    static final class Control
    {
        /** Under which it is kept in the settings. */
        final String id;
        final int bit;
        final RectF box = new RectF();
        /* The player's own: the middle, 0 to 1 over the window without the cutout; below 0 it is the port's place. */
        float x = -1, y = -1;
        int size = 100;
        boolean shown = true;
        /* The port's own size. */
        private int usual = 100;

        Control(String id, int bit) { this.id = id; this.bit = bit; }

        void reset()
        {
            x = y = -1;
            size = usual;
            shown = true;
        }
    }

    final Control dpad = new Control("dpad", DPAD), triangle = new Control("triangle", 0x1000), circle = new Control("circle", 0x2000),
        cross = new Control("cross", 0x4000), square = new Control("square", 0x8000), select = new Control("select", 0x0001),
        start = new Control("start", 0x0008), l1 = new Control("l1", 0x0400), l2 = new Control("l2", 0x0100),
        r1 = new Control("r1", 0x0800), r2 = new Control("r2", 0x0200), pause = new Control("pause", PAUSE);
    final Control[] all = { dpad, triangle, circle, cross, square, select, start, l1, l2, r1, r2, pause };

    final boolean menu;

    TouchLayout(boolean menu)
    {
        this.menu = menu;
        if (menu)
            start.usual = 150;      // the game's menus go on by it
    }

    /** The unit the sizes are given in, for the lettering. */
    float unit;
    private float left, width, height;

    /** "id x y size shown;..." of the controls that differ from the port's own. What is wrong in it is left out. */
    void read(SharedPreferences preferences)
    {
        for (Control c : all)
            c.reset();
        boolean own = menu && preferences.contains(GamePreferences.TOUCH_LAYOUT_MENU);
        // Till the menus' places are changed they are those of the race, as when there was one layout for both.
        String key = own ? GamePreferences.TOUCH_LAYOUT_MENU : GamePreferences.TOUCH_LAYOUT;
        for (String entry : preferences.getString(key, "").split(";"))
        {
            String[] part = entry.split(" ");
            if (part.length != 5)
                continue;
            for (Control c : all)
            {
                if (!c.id.equals(part[0]))
                    continue;
                try
                {
                    float x = Float.parseFloat(part[1]), y = Float.parseFloat(part[2]);
                    c.size = Math.max(LEAST, Math.min(MOST, Integer.parseInt(part[3])));
                    boolean moved = x >= 0 && x <= 1 && y >= 0 && y <= 1;
                    c.x = moved ? x : -1;
                    c.y = moved ? y : -1;
                    if (!own && c.size == 100)
                        c.size = c.usual;
                    c.shown = !part[4].equals("0");
                }
                catch (NumberFormatException wrong)
                {
                    c.reset();
                }
            }
        }
    }

    void write(SharedPreferences preferences)
    {
        StringBuilder text = new StringBuilder();
        for (Control c : all)
            if (c.x >= 0 || c.size != c.usual || !c.shown)
                text.append(c.id).append(' ').append(c.x).append(' ').append(c.y).append(' ').append(c.size).append(' ')
                    .append(c.shown ? 1 : 0).append(';');
        preferences.edit().putString(menu ? GamePreferences.TOUCH_LAYOUT_MENU : GamePreferences.TOUCH_LAYOUT, text.toString()).commit();
    }

    /** @param percent the size of all controls */
    void place(int w, int h, int insetLeft, int insetRight, int percent)
    {
        /* Sized by the window's height, or by its width where the window is narrow (split screen, an unfolded phone). */
        float u = Math.min(h, w * 0.6f) * percent / 100f;
        unit = u;
        left = insetLeft;
        width = Math.max(1, w - insetLeft - insetRight);
        height = Math.max(1, h);
        float right = left + width, middle = left + width / 2f;
        box(dpad, left + 0.25f * u, h - 0.30f * u, 0.38f * u, 0.38f * u);
        float cx = right - 0.27f * u, cy = h - 0.30f * u, step = 0.14f * u, d = 0.154f * u;
        box(triangle, cx, cy - step, d, d);
        box(circle, cx + step, cy, d, d);
        box(cross, cx, cy + step, d, d);
        box(square, cx - step, cy, d, d);
        box(select, middle - 0.12f * u, h - 0.07f * u, 0.18f * u, 0.08f * u);
        box(start, middle + 0.12f * u, h - 0.07f * u, 0.18f * u, 0.08f * u);
        /* As on the pad: 2 above 1. The pause is beside them, where a 4:3 picture leaves room. */
        box(l2, left + 0.16f * u, 0.09f * u, 0.24f * u, 0.11f * u);
        box(l1, left + 0.16f * u, 0.22f * u, 0.24f * u, 0.11f * u);
        box(r2, right - 0.16f * u, 0.09f * u, 0.24f * u, 0.11f * u);
        box(r1, right - 0.16f * u, 0.22f * u, 0.24f * u, 0.11f * u);
        box(pause, right - 0.35f * u, 0.09f * u, 0.11f * u, 0.11f * u);
    }

    private void box(Control c, float x, float y, float w, float h)
    {
        if (c.x >= 0)
        {
            x = left + c.x * width;
            y = c.y * height;
        }
        w *= c.size / 200f;
        h *= c.size / 200f;
        c.box.set(x - w, y - h, x + w, y + h);
    }

    /** The middle of a control goes there, but not out of the window. */
    void move(Control c, float x, float y)
    {
        c.x = Math.max(0, Math.min(1, (x - left) / width));
        c.y = Math.max(0, Math.min(1, y / height));
    }

    /** The control the finger is on or close by, the nearest; null if there is none. */
    Control at(float x, float y, boolean hiddenToo, float reach)
    {
        Control found = null;
        for (Control c : all)
        {
            if (!c.shown && !hiddenToo)
                continue;
            float dx = x - c.box.centerX(), dy = y - c.box.centerY();
            float far = c == dpad ? (float) Math.hypot(dx, dy) / (c.box.width() / 2f)
                : Math.max(Math.abs(dx) / (c.box.width() / 2f), Math.abs(dy) / (c.box.height() / 2f));
            if (far < reach)
            {
                reach = far;
                found = c;
            }
        }
        return found;
    }
}
