package dev.nfs3ps1.port;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.os.Build;

import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/** The language of the launcher and of the port's own messages. The game itself is in those of its disc. */
final class Language
{
    /** Those there are texts in, in the order of the list in the launcher: the same as in nfs3recompiled. */
    static final List<String> ALL = Collections.unmodifiableList(Arrays.asList(
        "en", "cs", "de", "es", "fr", "hr", "it", "hu", "nl", "pl", "pt", "ro", "sv", "tr", "el", "ru", "sr", "uk", "kk"));
    /** Each by its own name. */
    static final List<String> NAMES = Collections.unmodifiableList(Arrays.asList(
        "English", "Čeština", "Deutsch", "Español", "Français", "Hrvatski", "Italiano", "Magyar", "Nederlands", "Polski", "Português", "Română",
        "Svenska", "Türkçe", "Ελληνικά", "Русский", "Српски", "Українська", "Қазақша"));

    private Language() {}

    /** What was chosen in the launcher, "" for the system's. */
    static String chosen(Context context)
    {
        String chosen = GamePreferences.get(context).getString(GamePreferences.LANGUAGE, "");
        return ALL.contains(chosen) ? chosen : "";
    }

    /** What was chosen in the launcher; till then the first of the system's languages that there are texts in, or English. */
    static String current(Context context)
    {
        String chosen = chosen(context);
        if (!chosen.isEmpty())
            return chosen;
        // not the context's own: that one may be wrapped already
        Configuration configuration = Resources.getSystem().getConfiguration();
        if (Build.VERSION.SDK_INT < 24)
            return ALL.contains(configuration.locale.getLanguage()) ? configuration.locale.getLanguage() : ALL.get(0);
        for (int i = 0; i < configuration.getLocales().size(); ++i)
            if (ALL.contains(configuration.getLocales().get(i).getLanguage()))
                return configuration.getLocales().get(i).getLanguage();
        return ALL.get(0);
    }

    /** For attachBaseContext of everything that shows text. */
    static Context wrap(Context context)
    {
        Configuration configuration = new Configuration();      // only the language: size, density and the like stay the system's
        configuration.fontScale = 0;
        configuration.setLocale(Locale.forLanguageTag(current(context)));
        return context.createConfigurationContext(configuration);
    }
}
