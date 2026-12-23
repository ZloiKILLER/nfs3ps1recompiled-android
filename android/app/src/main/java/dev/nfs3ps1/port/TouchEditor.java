package dev.nfs3ps1.port;

import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.drawable.GradientDrawable;
import android.view.Gravity;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

/** Everything about the buttons on the screen, over whatever is behind it: they are dragged where they are to be, and a panel in the middle has
 * the settings of the one that is chosen, or of all. It is kept at once. The launcher shows it on an empty screen, the game over its picture. */
final class TouchEditor extends FrameLayout
{
    private static final int TEXT = 0xFFEFEEF8;

    private final SharedPreferences preferences;
    private final TouchPadView pad;
    private final TextView name;
    private final LinearLayout ofAll, ofOne;
    private SeekBar size;
    private CheckBox shown;
    private TouchLayout.Control chosen;

    /** @param menu the menus' buttons first, not the race's */
    TouchEditor(Context context, boolean menu, Runnable done)
    {
        super(context);
        preferences = GamePreferences.get(context);
        pad = new TouchPadView(context, true, new TouchPadView.Listener()
        {
            @Override public void chosen(TouchLayout.Control control) { show(control); }
        });
        pad.setRacing(!menu);
        addView(pad);

        LinearLayout panel = column();
        panel.setPadding(dp(16), dp(8), dp(16), dp(8));
        GradientDrawable back = new GradientDrawable();
        back.setColor(0xF01D103F);
        back.setCornerRadius(dp(16));
        RadioGroup which = new RadioGroup(context);
        which.setOrientation(LinearLayout.HORIZONTAL);
        RadioButton race = radio(R.string.touch_edit_race), menus = radio(R.string.touch_edit_menu);
        which.addView(race, half());
        which.addView(menus, half());
        which.check((menu ? menus : race).getId());
        which.setOnCheckedChangeListener((group, id) ->
        {
            pad.choose(null);
            pad.setRacing(id == race.getId());
            show(null);
        });
        panel.addView(which);
        name = text();
        panel.addView(name);

        ofAll = column();
        CheckBox enabled = box(R.string.touch_enabled);
        enabled.setChecked(preferences.getBoolean(GamePreferences.TOUCH, true));
        enabled.setOnClickListener(view -> preferences.edit().putBoolean(GamePreferences.TOUCH, enabled.isChecked()).commit());
        ofAll.addView(enabled);
        forAll(R.string.touch_size, GamePreferences.TOUCH_SIZE, GamePreferences.touchSize(preferences),
            GamePreferences.TOUCH_SIZE_LEAST, GamePreferences.TOUCH_SIZE_MOST);
        forAll(R.string.touch_opacity, GamePreferences.TOUCH_OPACITY, GamePreferences.touchOpacity(preferences),
            GamePreferences.TOUCH_OPACITY_LEAST, GamePreferences.TOUCH_OPACITY_MOST);
        panel.addView(ofAll);

        ofOne = column();
        size = slider(TouchLayout.LEAST, TouchLayout.MOST, 100, value ->
        {
            pad.resizeChosen(value);
            title();
        });
        ofOne.addView(size);
        shown = box(R.string.touch_shown);
        shown.setOnClickListener(view -> pad.showChosen(shown.isChecked()));
        ofOne.addView(shown);
        panel.addView(ofOne);

        LinearLayout row = new LinearLayout(context);
        Button reset = new Button(context), end = new Button(context);
        reset.setText(R.string.touch_reset);
        end.setText(R.string.touch_done);
        reset.setOnClickListener(view -> new AlertDialog.Builder(context)
            .setMessage(R.string.touch_reset_question)
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton(R.string.touch_reset, (dialog, button) ->
            {
                pad.resetLayout();
                show(chosen);
            })
            .show());
        end.setOnClickListener(view -> done.run());
        row.addView(reset, half());
        row.addView(end, half());
        panel.addView(row);

        ScrollView frame = new ScrollView(context);         // a low window has no room for all of it
        frame.setBackground(back);
        frame.setClickable(true);                           // a touch on it is not one on a button behind it
        frame.addView(panel);
        pad.setPanel(frame);
        addView(frame, new LayoutParams(dp(300), LayoutParams.WRAP_CONTENT, Gravity.CENTER));
        show(null);
    }

    private void show(TouchLayout.Control control)
    {
        chosen = control;
        ofAll.setVisibility(control == null ? VISIBLE : GONE);
        ofOne.setVisibility(control == null ? GONE : VISIBLE);
        if (control != null)
        {
            size.setProgress(control.size - TouchLayout.LEAST);
            shown.setChecked(control.shown);
        }
        title();
    }

    private void title()
    {
        if (chosen == null)
        {
            name.setText(R.string.touch_choose);
            return;
        }
        int[] ids = { R.string.touch_dpad, R.string.touch_triangle, R.string.touch_circle, R.string.touch_cross, R.string.touch_square };
        Context context = getContext();
        String text = chosen == pad.layout.pause ? context.getString(R.string.touch_pause) : chosen.id.toUpperCase(java.util.Locale.ROOT);
        for (int i = 0; i < ids.length; i++)
            if (chosen == pad.layout.all[i])
                text = context.getString(ids[i]);
        name.setText(context.getString(R.string.touch_chosen, text, chosen.size));
    }

    // ---- what the panel is made of ---------------------------------------------

    private interface Taken { void value(int value); }

    private void forAll(int label, String key, int now, int least, int most)
    {
        TextView words = text();
        String told = getContext().getString(R.string.touch_chosen);
        words.setText(String.format(told, getContext().getString(label), now));
        ofAll.addView(words);
        ofAll.addView(slider(least, most, now, value ->
        {
            words.setText(String.format(told, getContext().getString(label), value));
            preferences.edit().putInt(key, value).apply();
            pad.readSettings();
        }));
    }

    private SeekBar slider(int least, int most, int now, Taken taken)
    {
        SeekBar bar = new SeekBar(getContext());
        bar.setMax(most - least);               // it counts from the least: setMin is of Android 8
        bar.setProgress(now - least);
        bar.setPadding(dp(12), dp(6), dp(12), dp(6));
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener()
        {
            @Override public void onProgressChanged(SeekBar moved, int value, boolean byHand)
            {
                if (byHand)
                    taken.value(value + least);
            }
            @Override public void onStartTrackingTouch(SeekBar moved) {}
            @Override public void onStopTrackingTouch(SeekBar moved) {}
        });
        return bar;
    }

    private LinearLayout column()
    {
        LinearLayout column = new LinearLayout(getContext());
        column.setOrientation(LinearLayout.VERTICAL);
        return column;
    }

    private TextView text()
    {
        TextView view = new TextView(getContext());
        view.setTextColor(TEXT);
        return view;
    }

    private CheckBox box(int words)
    {
        CheckBox view = new CheckBox(getContext());
        view.setText(words);
        view.setTextColor(TEXT);
        return view;
    }

    private RadioButton radio(int words)
    {
        RadioButton view = new RadioButton(getContext());
        view.setId(generateViewId());
        view.setText(words);
        view.setTextColor(TEXT);
        return view;
    }

    private static LinearLayout.LayoutParams half()
    {
        return new RadioGroup.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1);
    }

    private int dp(int value)
    {
        return Math.round(value * getResources().getDisplayMetrics().density);
    }
}
