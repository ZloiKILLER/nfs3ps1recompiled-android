package dev.nfs3ps1.port;

import android.content.Context;

/** What the native side tells the player (runtime/texts.h), in the launcher's language. */
final class Texts
{
    /** In the order of runtime/texts.h. */
    private static final int[] ALL = {
        R.string.image_broken, R.string.image_not_ps1, R.string.image_not_cd, R.string.image_discs, R.string.image_pbp, R.string.image_locked,
        R.string.image_archive, R.string.image_cso, R.string.image_sheet, R.string.image_missing, R.string.image_closed, R.string.image_unread,
        R.string.image_parent, R.string.image_chd, R.string.image_other, R.string.image_edition, R.string.image_damaged, R.string.image_changed,
        R.string.stopped, R.string.stopped_graphics, R.string.start_failed, R.string.start_no_image, R.string.start_no_graphics,
    };

    private Texts() {}

    static String[] of(Context context)
    {
        Context words = Language.wrap(context);
        String[] texts = new String[ALL.length];
        for (int i = 0; i < ALL.length; ++i)
            texts[i] = words.getString(ALL[i]);
        return texts;
    }
}
