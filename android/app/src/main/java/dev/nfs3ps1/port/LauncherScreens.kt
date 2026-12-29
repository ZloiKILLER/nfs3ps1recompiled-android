package dev.nfs3ps1.port

import android.graphics.Typeface
import android.text.Spanned
import android.text.format.Formatter
import android.text.style.StyleSpan
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.focusable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.BasicText
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.text.TextAutoSize
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Edit
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.key
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.SpanStyle
import androidx.compose.ui.text.TextRange
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.buildAnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardCapitalization
import androidx.compose.ui.text.input.TextFieldValue
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp

private enum class Screen { Main, Data, Images, Cards, Logs, Language, Controls, Touch, Gamepads, Display, Help, Advanced }

/* Below this width a window gets one column instead of two. */
private val NARROW = 640.dp

/* Letters of an image's name. */
private const val TITLE_MOST = 40

private const val AUTHOR = "ZloiKILLER \u00a9 2026"

@Composable
fun LauncherScreens(a: LauncherActivity) {
    var screen by rememberSaveable { mutableStateOf(Screen.Main) }
    val back = {
        if (a.capturingSlot >= 0) a.capturingSlot = -1      // the waiting ends, not the screen it is on
        else {
            if (screen == Screen.Images) ImageImport.forget()
            screen = when (screen) {
                Screen.Touch, Screen.Gamepads -> Screen.Controls
                Screen.Images, Screen.Cards, Screen.Logs -> Screen.Data
                else -> Screen.Main
            }
        }
    }
    BackHandler(enabled = screen != Screen.Main) { back() }
    // The copying of an image ends if the system puts the application to sleep.
    LocalView.current.keepScreenOn = ImageImport.busy || a.updatePercent >= 0
    LaunchedEffect(ImageImport.busy) { if (!ImageImport.busy) a.lookAround() }
    when (screen) {
        Screen.Main -> MainScreen(a) { screen = it }
        Screen.Data -> DataScreen(back) { screen = it }
        Screen.Images -> ImagesScreen(a, back)
        Screen.Cards -> CardsScreen(a, back)
        Screen.Logs -> LogsScreen(a, back)
        Screen.Language -> LanguageScreen(a, back)
        Screen.Controls -> ControlsScreen(a, back) { screen = it }
        Screen.Touch -> TouchScreen(a, back)
        Screen.Gamepads -> GamepadsScreen(a, back)
        Screen.Display -> DisplayScreen(a, back)
        Screen.Help -> HelpScreen(a, back)
        Screen.Advanced -> AdvancedScreen(a, back)
    }
    a.question?.let { question ->
        val close = { a.question = null }
        AlertDialog(
            onDismissRequest = close,
            confirmButton = {
                TextButton({
                    close()
                    question.action()
                }, Modifier.focusRim(RoundedCornerShape(50))) { Text(question.yes, color = GameColors.Gold, fontWeight = FontWeight.Bold) }
            },
            dismissButton = { TextButton(close, Modifier.firstFocus().focusRim(RoundedCornerShape(50))) { Text(stringResource(android.R.string.cancel), color = GameColors.MenuBlue) } },
            title = question.title?.let { { Text(it, color = GameColors.Silver) } },
            text = {
                val scroll = rememberScrollState()          // what is new in a version may be long
                Text(question.text, Modifier.scrollBar(scroll).focusRim(RoundedCornerShape(8.dp)).focusable(scroll.maxValue > 0).verticalScroll(scroll), color = GameColors.Silver)
            },
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
        )
    }
}

@Composable
private fun MainScreen(a: LauncherActivity, open: (Screen) -> Unit) {
    val none = a.image?.state == GameImage.State.NONE
    val several = a.image?.state == GameImage.State.SEVERAL
    BoxWithConstraints(Modifier.fillMaxSize().windowInsetsPadding(LauncherInsets).padding(24.dp)) {
        val narrow = maxWidth < NARROW
        val trouble = trouble(a)
        val tight = trouble != null || ImageImport.busy || a.update != null     // room for what is said under Play
        val card = @Composable { modifier: Modifier ->
            Column(
                modifier
                    .clip(RoundedCornerShape(24.dp))
                    .background(GameColors.PanelFill)
                    .border(1.dp, GameColors.PillEdge.copy(alpha = 0.5f), RoundedCornerShape(24.dp))
                    .then(if (narrow) Modifier else Modifier.verticalScroll(rememberScrollState()))     // a narrow window scrolls as a whole
                    .padding(if (tight) 20.dp else 28.dp),
                verticalArrangement = Arrangement.Center,
            ) {
                val title = if (a.update == null) 46 else if (trouble == null) 32 else 24
                key(title) { GameTitle(title) }         // BasicText keeps its old size when only the limit changes
                Spacer(Modifier.height(if (a.update != null) 10.dp else if (tight) 16.dp else 40.dp))
                // On a new phone the way to the game begins with its image.
                GoldButton(
                    stringResource(if (none || several) R.string.image_pick else R.string.play),
                    onClick = { if (none) a.askForImage() else if (several) open(Screen.Images) else a.startGame() },
                    enabled = !ImageImport.busy && a.updatePercent < 0 && (none || several || a.image?.file != null && a.check?.right != false),
                    modifier = Modifier.fillMaxWidth().firstFocus(ImageImport.busy, a.question == null),
                    height = if (tight) 56.dp else 72.dp,
                )
                if (tight) Spacer(Modifier.height(10.dp))
                if (ImageImport.busy) ImportProgress()
                else if (trouble != null) Hint(trouble, color = GameColors.Gold)
                UpdateOffer(a)
            }
        }
        val menu = @Composable { each: Modifier ->
            MenuButton(stringResource(R.string.controls_hub), { open(Screen.Controls) }, each, height = 44.dp)
            MenuButton(stringResource(R.string.display_settings), { open(Screen.Display) }, each, height = 44.dp)
            MenuButton(stringResource(R.string.data_settings), { open(Screen.Data) }, each, height = 44.dp)
            MenuButton(stringResource(R.string.language_label), { open(Screen.Language) }, each, height = 44.dp)
            MenuButton(stringResource(R.string.help), { open(Screen.Help) }, each, height = 44.dp)
            MenuButton(stringResource(R.string.advanced), { open(Screen.Advanced) }, each, height = 44.dp)
        }
        val corner = @Composable { text: String -> Text(text, color = GameColors.Muted, fontSize = 12.sp, letterSpacing = 1.sp, maxLines = 1) }
        if (narrow) {
            val scroll = rememberScrollState()
            Column(Modifier.fillMaxSize().scrollBar(scroll).verticalScroll(scroll), verticalArrangement = Arrangement.spacedBy(12.dp)) {
                card(Modifier.fillMaxWidth())
                menu(Modifier.fillMaxWidth())
                Row(Modifier.fillMaxWidth().padding(top = 8.dp), horizontalArrangement = Arrangement.SpaceBetween) {
                    corner(AUTHOR)
                    corner(a.versionLabel())
                }
            }
        } else {
            val block = (maxHeight - 48.dp).coerceIn(260.dp, 440.dp)
            Row(
                Modifier.align(Alignment.Center).fillMaxWidth().height(block),
                horizontalArrangement = Arrangement.spacedBy(24.dp),
            ) {
                card(Modifier.weight(1.25f).fillMaxHeight())
                Column(Modifier.weight(1f).fillMaxHeight(), verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    menu(Modifier.fillMaxWidth().weight(1f))
                }
            }
            // Half way between the two columns and the edge of the screen, in line with their outer sides.
            val below = (maxHeight - block) / 2 + 24.dp
            val trailing = with(LocalDensity.current) { 0.5.sp.toDp() }     // half of the room that is left after the last letter
            Box(Modifier.align(Alignment.BottomStart).offset(y = 24.dp).height(below), contentAlignment = Alignment.CenterStart) { corner(AUTHOR) }
            Box(Modifier.align(Alignment.BottomEnd).offset(x = trailing, y = 24.dp).height(below), contentAlignment = Alignment.CenterEnd) { corner(a.versionLabel()) }
        }
    }
}

/* A newer version: what it is and what to do about it, or how far its download is. Nothing when there is none. */
@Composable
private fun UpdateOffer(a: LauncherActivity) {
    val release = a.update ?: return
    Text(stringResource(R.string.update_available, release.version, a.versionLabel()), Modifier.padding(vertical = 6.dp), color = GameColors.Gold, fontWeight = FontWeight.Bold)
    if (a.updatePercent >= 0) {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            LinearProgressIndicator(
                progress = { a.updatePercent.coerceIn(0, 100) / 100f },
                modifier = Modifier.weight(1f),
                color = GameColors.Gold,
                trackColor = GameColors.Pill,
            )
            Hint("${a.updatePercent}%")
            LowButton(stringResource(android.R.string.cancel), { a.cancelUpdate() })
        }
    } else {
        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            LowButton(stringResource(R.string.update_download), { a.downloadUpdate() }, Modifier.weight(1f))
            LowButton(stringResource(R.string.update_whats_new), { a.showUpdateNotes() }, Modifier.weight(1f))
            LowButton(stringResource(R.string.update_skip), { a.skipUpdate() }, Modifier.weight(1f))
        }
    }
}

/* Lower than QuietButton: the card with Play has room for one short row. */
@Composable
private fun LowButton(text: String, onClick: () -> Unit, modifier: Modifier = Modifier) {
    val shape = RoundedCornerShape(50)
    OutlinedButton(
        onClick = onClick,
        modifier = modifier.focusRim(shape).heightIn(min = 40.dp),
        shape = shape,
        border = BorderStroke(1.dp, GameColors.PillEdge),
        contentPadding = PaddingValues(horizontal = 10.dp, vertical = 4.dp),
    ) {
        BasicText(text, style = TextStyle(color = GameColors.MenuBlue, fontWeight = FontWeight.SemiBold), maxLines = 1,
            overflow = TextOverflow.Ellipsis, autoSize = TextAutoSize.StepBased(minFontSize = 9.sp, maxFontSize = 14.sp))
    }
}

/* The name as the game's title card has it: heavy white capitals in two lines, fitted to the card's width. */
@Composable
private fun GameTitle(largest: Int) {
    BasicText(
        "NEED FOR SPEED III\nHOT PURSUIT",
        modifier = Modifier.fillMaxWidth(),
        style = TextStyle(
            fontWeight = FontWeight.Black,
            letterSpacing = 0.5.sp,
            color = GameColors.Silver,
            textAlign = TextAlign.Center,
        ),
        maxLines = 2,
        autoSize = TextAutoSize.StepBased(minFontSize = 16.sp, maxFontSize = largest.sp),
    )
}

/* Why the game cannot be started, or what came of the last import; null if all is well. */
@Composable
private fun trouble(a: LauncherActivity): String? {
    val check = a.check
    return when {
        ImageImport.problem != null -> stringResource(R.string.import_not, ImageImport.problem ?: "")
        a.image?.state == GameImage.State.NONE -> stringResource(R.string.image_none)
        a.image?.state == GameImage.State.SEVERAL -> stringResource(R.string.image_several)
        check != null && !check.right -> check.why
        else -> null
    }
}

@Composable
private fun ImportProgress() {
    val percent = ImageImport.percent
    Hint(if (percent < 100) stringResource(R.string.import_copying, percent) else stringResource(R.string.import_checking))
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
        LinearProgressIndicator(
            progress = { percent.coerceIn(0, 100) / 100f },
            modifier = Modifier.weight(1f),
            color = GameColors.Gold,
            trackColor = GameColors.Pill,
        )
        QuietButton(stringResource(android.R.string.cancel), { ImageImport.cancel() })
    }
}

@Composable
private fun DataScreen(onBack: () -> Unit, open: (Screen) -> Unit) {
    ScreenFrame(stringResource(R.string.data_settings), onBack = onBack) {
        MenuButton(stringResource(R.string.images_title), { open(Screen.Images) }, Modifier.fillMaxWidth())
        MenuButton(stringResource(R.string.saves_title), { open(Screen.Cards) }, Modifier.fillMaxWidth())
        MenuButton(stringResource(R.string.logs_title), { open(Screen.Logs) }, Modifier.fillMaxWidth())
    }
}

/* What an image is called in the list: by the player, else by its edition, else as its file. */
@Composable
private fun title(image: LauncherActivity.Image): String = image.title.ifEmpty {
    when (image.check?.serial) {
        "SLUS-00620" -> stringResource(R.string.edition_america)
        "SLES-01154" -> stringResource(R.string.edition_europe)
        "SLPS-01593" -> stringResource(R.string.edition_japan)
        else -> image.name
    }
}

/* Bringing an image in, and all that there are: which one is played, their names, and away with them. */
@Composable
private fun ImagesScreen(a: LauncherActivity, onBack: () -> Unit) {
    val image = a.image ?: return
    ScreenFrame(stringResource(R.string.images_title), onBack = onBack) {
        Panel {
            if (ImageImport.busy) ImportProgress()
            else {
                ImageImport.problem?.let { Hint(stringResource(R.string.import_not, it), color = GameColors.Gold) }
                GoldButton(stringResource(R.string.image_import), { a.askForImage() }, Modifier.fillMaxWidth())
            }
            Hint(stringResource(R.string.image_kinds))
        }
        if (image.state == GameImage.State.NONE) Hint(stringResource(R.string.image_none), color = GameColors.Gold)
        if (image.state == GameImage.State.SEVERAL) Hint(stringResource(R.string.image_several), color = GameColors.Gold)
        a.images.forEach { key(it.name) { ImageRow(a, it) } }
        if (a.images.size > 1) Hint(stringResource(R.string.images_saves))
        Hint(stringResource(R.string.image_folder, image.folder))
    }
    a.renaming?.let { RenameDialog(a, it) }
}

@Composable
private fun ImageRow(a: LauncherActivity, image: LauncherActivity.Image) {
    val check = image.check
    val title = title(image)
    val shape = RoundedCornerShape(20.dp)
    Panel(if (image.playing) Modifier.border(2.dp, GameColors.Gold, shape) else Modifier) {
        BoxWithConstraints {
            val narrow = maxWidth < NARROW
            val about = @Composable { modifier: Modifier ->
                Column(modifier) {
                    Text(
                        title,
                        color = if (image.playing) GameColors.Gold else GameColors.Silver,
                        fontWeight = if (image.playing) FontWeight.Bold else FontWeight.Normal,
                        style = MaterialTheme.typography.titleMedium,
                        maxLines = 2,
                        overflow = TextOverflow.Ellipsis,
                    )
                    val serial = check?.serial ?: ""
                    Hint(listOf(serial, Formatter.formatShortFileSize(a, image.size), image.name).filter { it.isNotEmpty() && it != title }.joinToString(" \u00b7 "))
                    when {
                        check == null -> Hint(stringResource(R.string.import_checking))
                        !check.right -> Hint(check.why, color = GameColors.Gold)
                        !check.whole -> Hint(stringResource(R.string.image_quiet), color = GameColors.Gold)
                    }
                }
            }
            val buttons = @Composable {
                IconButton({ a.renaming = image }, Modifier.focusRim(RoundedCornerShape(50))) {
                    Icon(Icons.Filled.Edit, contentDescription = stringResource(R.string.image_rename), tint = GameColors.MenuBlue)
                }
                if (image.playing) Text(stringResource(R.string.image_playing), color = GameColors.Gold, style = MaterialTheme.typography.labelLarge)
                else MenuButton(stringResource(R.string.image_play), { a.chooseImage(image.name) }, enabled = check?.right == true && !ImageImport.busy, height = 48.dp)
                QuietButton(stringResource(R.string.delete), { a.deleteImage(image.name, title) }, enabled = !ImageImport.busy)
            }
            val gap = Arrangement.spacedBy(10.dp)
            if (narrow) Column(verticalArrangement = gap) {
                about(Modifier.fillMaxWidth())
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = gap) { buttons() }
            }
            else Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = gap) {
                about(Modifier.weight(1f))
                buttons()
            }
        }
    }
}

/* The name in a field, chosen whole so that typing replaces it. Nothing in it gives the edition's name back. */
@Composable
private fun RenameDialog(a: LauncherActivity, image: LauncherActivity.Image) {
    val now = title(image)
    var field by remember(image.name) { mutableStateOf(TextFieldValue(now, TextRange(0, now.length))) }
    val focus = remember { FocusRequester() }
    val close = { a.renaming = null }
    val confirm = {
        if (field.text != now) a.renameImage(image.name, field.text)
        close()
    }
    AlertDialog(
        onDismissRequest = close,
        confirmButton = {
            TextButton(confirm, Modifier.focusRim(RoundedCornerShape(50))) { Text(stringResource(android.R.string.ok), color = GameColors.Gold, fontWeight = FontWeight.Bold) }
        },
        dismissButton = { TextButton(close, Modifier.focusRim(RoundedCornerShape(50))) { Text(stringResource(android.R.string.cancel), color = GameColors.MenuBlue) } },
        title = { Text(stringResource(R.string.image_rename), color = GameColors.Gold, fontWeight = FontWeight.Black) },
        text = {
            OutlinedTextField(
                value = field,
                // a file's name may be longer than that: then the cursor still moves in it, and letters can go
                onValueChange = { if (it.text.length <= maxOf(TITLE_MOST, field.text.length)) field = it },
                singleLine = true,
                keyboardOptions = KeyboardOptions(capitalization = KeyboardCapitalization.Sentences, imeAction = ImeAction.Done),
                keyboardActions = KeyboardActions(onDone = { confirm() }),
                modifier = Modifier.fillMaxWidth().focusRequester(focus),
            )
        },
        containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
    )
    LaunchedEffect(image.name) { focus.requestFocus() }
}

/* The memory cards. */
@Composable
private fun CardsScreen(a: LauncherActivity, onBack: () -> Unit) {
    ScreenFrame(stringResource(R.string.saves_title), onBack = onBack) {
        Panel {
            Hint(stringResource(R.string.saves_note))
            a.cards.forEachIndexed { slot, card ->
                Text(
                    stringResource(R.string.card_name, slot + 1) + ": " + when {
                        card == null -> stringResource(R.string.card_none)
                        card.used < 0 -> stringResource(R.string.card_bad)
                        else -> stringResource(R.string.card_used, card.used, MemoryCard.BLOCKS)
                    },
                    color = GameColors.Silver,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    MenuButton(stringResource(R.string.import_saves), { a.askForCard(slot) }, Modifier.weight(1f), enabled = !a.cardBusy)
                    MenuButton(stringResource(R.string.export_saves), { a.exportCard(slot) }, Modifier.weight(1f), enabled = card != null && !a.cardBusy)
                }
            }
            a.cardNotice?.let { Hint(it, color = GameColors.Gold) }
        }
    }
}

/* What the game has written down: to a file, to another application, to the developer, or gone (LogBundle). */
@Composable
private fun LogsScreen(a: LauncherActivity, onBack: () -> Unit) {
    val files = remember(a.logsBusy, a.returned) { LogBundle.files(a) }
    LaunchedEffect(Unit) { if (!a.logsBusy) a.logsNotice = null }
    ScreenFrame(stringResource(R.string.logs_title), onBack = onBack) {
        Panel {
            Hint(stringResource(R.string.logs_note))
            Text(
                if (files.isEmpty()) stringResource(R.string.logs_none)
                else stringResource(R.string.logs_files, files.size, Formatter.formatShortFileSize(a, LogBundle.bytes(files))),
                color = GameColors.Silver,
            )
            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                MenuButton(stringResource(R.string.logs_export), { a.exportLogs() }, Modifier.weight(1f), enabled = !a.logsBusy)
                MenuButton(stringResource(R.string.logs_share), { a.sendLogs(false) }, Modifier.weight(1f), enabled = !a.logsBusy)
            }
            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                MenuButton(stringResource(R.string.logs_send), { a.sendLogs(true) }, Modifier.weight(1f), enabled = !a.logsBusy)
                MenuButton(stringResource(R.string.logs_clear), { a.clearLogs() }, Modifier.weight(1f), enabled = !a.logsBusy)
            }
            a.logsNotice?.let { Hint(it, color = GameColors.Gold) }
        }
    }
}

/* Each language by its own name. The launcher is made anew in the one that was chosen. */
@Composable
private fun LanguageScreen(a: LauncherActivity, onBack: () -> Unit) {
    val tags = listOf("") + Language.ALL
    val current = tags.indexOf(Language.chosen(a))
    ScreenFrame(stringResource(R.string.language_label), onBack = onBack) {
        Panel {
            ChoiceList(listOf(stringResource(R.string.language_system)) + Language.NAMES, current) { index ->
                if (index != current) {
                    GamePreferences.get(a).edit().putString(GamePreferences.LANGUAGE, tags[index]).commit()
                    a.recreate()
                }
            }
        }
        Hint(stringResource(R.string.language_note))
    }
}

@Composable
private fun ControlsScreen(a: LauncherActivity, onBack: () -> Unit, open: (Screen) -> Unit) {
    ScreenFrame(stringResource(R.string.controls_hub), onBack = onBack) {
        if (a.touches) MenuButton(stringResource(R.string.touch_settings), { open(Screen.Touch) }, Modifier.fillMaxWidth())
        MenuButton(stringResource(R.string.gamepads_title), { open(Screen.Gamepads) }, Modifier.fillMaxWidth())
    }
}

/* Which gamepad is whose. */
@Composable
private fun GamepadsScreen(a: LauncherActivity, onBack: () -> Unit) {
    val preferences = remember { GamePreferences.get(a) }
    var edits by remember { mutableIntStateOf(0) }
    val pads = remember(a.padsChanged, edits) { GamepadSlots.resolve(preferences) }
    ScreenFrame(stringResource(R.string.gamepads_title), onBack = onBack) {
        Hint(stringResource(R.string.gamepads_hint))
        Hint(stringResource(R.string.gamepads_pause))
        val players = @Composable { modifier: Modifier ->
            for (slot in 0 until GamepadSlots.COUNT) {
                val pad = pads[slot]
                val pinned = remember(a.padsChanged, edits) { GamepadSlots.assigned(preferences, slot).isNotEmpty() }
                val waits = a.capturingSlot == slot
                Panel(modifier) {
                    Label(stringResource(R.string.gamepad_player, slot + 1))
                    Text(
                        when {
                            waits -> stringResource(R.string.gamepad_press)
                            pinned && pad != null -> pad.name
                            pinned -> stringResource(R.string.gamepad_absent, GamepadSlots.assignedName(preferences, slot))
                            pad != null -> stringResource(R.string.gamepad_auto_now, pad.name)
                            else -> stringResource(R.string.gamepad_auto_none)
                        },
                        color = if (waits) GameColors.Gold else GameColors.MenuBlue,
                        minLines = 2,
                        style = MaterialTheme.typography.bodyMedium,
                    )
                    MenuButton(stringResource(R.string.gamepad_assign), { a.capturingSlot = slot }, Modifier.fillMaxWidth())
                    QuietButton(stringResource(R.string.gamepad_auto), {
                        a.capturingSlot = -1
                        GamepadSlots.useAutomatic(preferences, slot)
                        edits++
                    }, Modifier.fillMaxWidth(), enabled = pinned)
                }
            }
        }
        BoxWithConstraints(Modifier.fillMaxWidth()) {
            if (maxWidth < NARROW) Column(verticalArrangement = Arrangement.spacedBy(12.dp)) { players(Modifier.fillMaxWidth()) }
            else Row(horizontalArrangement = Arrangement.spacedBy(16.dp)) { players(Modifier.weight(1f)) }
        }
    }
}

@Composable
private fun DisplayScreen(a: LauncherActivity, onBack: () -> Unit) {
    val preferences = remember { GamePreferences.get(a) }
    var scale by remember { mutableIntStateOf(GamePreferences.scale(preferences)) }
    val suits = remember { Device.scale(a) }
    var steady by remember { mutableStateOf(preferences.getBoolean(GamePreferences.STEADY, false)) }
    var fullColour by remember { mutableStateOf(preferences.getBoolean(GamePreferences.FULL_COLOUR, true)) }
    var softTextures by remember { mutableStateOf(preferences.getBoolean(GamePreferences.SOFT_TEXTURES, true)) }
    var softEdges by remember { mutableStateOf(preferences.getBoolean(GamePreferences.SOFT_EDGES, true)) }
    var sharp by remember { mutableStateOf(preferences.getBoolean(GamePreferences.SHARP, true)) }
    var softLights by remember { mutableStateOf(preferences.getBoolean(GamePreferences.SOFT_LIGHTS, true)) }
    var haze by remember { mutableStateOf(preferences.getBoolean(GamePreferences.HAZE, true)) }
    var television by remember { mutableStateOf(preferences.getBoolean(GamePreferences.TELEVISION, false)) }
    var detail by remember { mutableStateOf(preferences.getBoolean(GamePreferences.DETAIL, true)) }
    var distance by remember { mutableIntStateOf(GamePreferences.distance(preferences)) }
    var format by remember { mutableIntStateOf(GamePreferences.format(preferences)) }
    var rate by remember { mutableIntStateOf(GamePreferences.rate(preferences)) }
    val fastest = remember { a.fastestRefresh() }
    var gles by remember { mutableIntStateOf(GamePreferences.gles(preferences)) }
    var movies by remember { mutableStateOf(preferences.getBoolean(GamePreferences.MOVIES, true)) }
    var skipHidden by remember { mutableStateOf(preferences.getBoolean(GamePreferences.SKIP_HIDDEN, true)) }
    ScreenFrame(stringResource(R.string.display_settings), onBack = onBack) {
        Hint(stringResource(R.string.display_note))
        Panel {
            Label(stringResource(R.string.resolution))
            BoxWithConstraints(Modifier.fillMaxWidth()) {
                val inRow = if (maxWidth < NARROW) 3 else GamePreferences.MAX_SCALE
                val automatic = stringResource(R.string.gamepad_auto_now, "${240 * GamePreferences.scale(GamePreferences.SCALE_AUTO, format, suits)}p")
                Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    (listOf(listOf(GamePreferences.SCALE_AUTO)) + (1..GamePreferences.MAX_SCALE).chunked(inRow)).forEach { row ->
                        SegmentedChoice(row.map { if (it == GamePreferences.SCALE_AUTO) automatic else "${240 * it}p" }, row.indexOf(scale), { index ->
                            scale = row[index]
                            preferences.edit().putInt(GamePreferences.SCALE, scale).commit()
                        })
                    }
                }
            }
            Hint(when {
                scale == GamePreferences.SCALE_AUTO -> stringResource(R.string.resolution_auto)
                scale == 1 -> stringResource(R.string.resolution_ps1)
                else -> stringResource(R.string.resolution_times, scale)
            })
        }
        Panel {
            SwitchRow(
                stringResource(R.string.steady),
                steady,
                {
                    steady = it
                    preferences.edit().putBoolean(GamePreferences.STEADY, it).commit()
                },
                stringResource(R.string.steady_note),
            )
        }
        Panel {
            SwitchRow(
                stringResource(R.string.full_colour),
                fullColour,
                {
                    fullColour = it
                    preferences.edit().putBoolean(GamePreferences.FULL_COLOUR, it).commit()
                },
                stringResource(R.string.full_colour_note),
            )
            SwitchRow(
                stringResource(R.string.soft_textures),
                softTextures,
                {
                    softTextures = it
                    preferences.edit().putBoolean(GamePreferences.SOFT_TEXTURES, it).commit()
                },
                if (softTextures && !steady) stringResource(R.string.soft_textures_steady, stringResource(R.string.steady))
                else stringResource(R.string.soft_textures_note),
            )
            SwitchRow(
                stringResource(R.string.soft_edges),
                softEdges,
                {
                    softEdges = it
                    preferences.edit().putBoolean(GamePreferences.SOFT_EDGES, it).commit()
                },
                stringResource(R.string.soft_edges_note),
            )
        }
        Panel {
            SwitchRow(
                stringResource(R.string.sharp_gauges),
                sharp,
                {
                    sharp = it
                    preferences.edit().putBoolean(GamePreferences.SHARP, it).commit()
                },
                stringResource(R.string.sharp_gauges_note),
            )
            SwitchRow(
                stringResource(R.string.soft_lights),
                softLights,
                {
                    softLights = it
                    preferences.edit().putBoolean(GamePreferences.SOFT_LIGHTS, it).commit()
                },
                stringResource(R.string.soft_lights_note),
            )
            SwitchRow(
                stringResource(R.string.haze),
                haze,
                {
                    haze = it
                    preferences.edit().putBoolean(GamePreferences.HAZE, it).commit()
                },
                stringResource(R.string.haze_note),
            )
        }
        Panel {
            SwitchRow(
                stringResource(R.string.television),
                television,
                {
                    television = it
                    preferences.edit().putBoolean(GamePreferences.TELEVISION, it).commit()
                },
            )
        }
        Panel {
            SwitchRow(
                stringResource(R.string.detail),
                detail,
                {
                    detail = it
                    preferences.edit().putBoolean(GamePreferences.DETAIL, it).commit()
                },
                stringResource(R.string.detail_note),
            )
        }
        Panel {
            Label(stringResource(R.string.distance))
            SegmentedChoice(
                GamePreferences.DISTANCES.map { if (it == 1) stringResource(R.string.distance_ps1) else "${it}x" },
                GamePreferences.DISTANCES.indexOf(distance),
                {
                    distance = GamePreferences.DISTANCES[it]
                    preferences.edit().putInt(GamePreferences.DISTANCE, distance).commit()
                },
            )
            Hint(stringResource(when (distance) {
                1 -> R.string.distance_ps1_note
                2 -> R.string.distance_2_note
                else -> R.string.distance_4_note
            }))
        }
        Panel {
            Label(stringResource(R.string.format))
            SegmentedChoice(
                listOf(stringResource(R.string.format_4_3), stringResource(R.string.format_wide), stringResource(R.string.format_stretched)),
                format,
                {
                    format = it
                    preferences.edit().putInt(GamePreferences.FORMAT, it).commit()
                },
            )
            Hint(stringResource(when (format) {
                GamePreferences.FORMAT_WIDE -> R.string.format_wide_note
                GamePreferences.FORMAT_STRETCHED -> R.string.format_stretched_note
                else -> R.string.format_4_3_note
            }))
        }
        Panel {
            Label(stringResource(R.string.rate))
            SegmentedChoice(GamePreferences.RATES.map { if (it == GamePreferences.RATE_MAX) "Max" else "$it" }, GamePreferences.RATES.indexOf(rate), {
                rate = GamePreferences.RATES[it]
                preferences.edit().putInt(GamePreferences.RATE, rate).commit()
            })
            Hint(when {
                rate == 30 -> stringResource(R.string.rate_30_note)
                rate == 60 -> stringResource(R.string.rate_60_note)
                fastest < 105 && rate == 120 -> stringResource(R.string.rate_120_screen, fastest, fastest)
                rate == GamePreferences.RATE_MAX -> stringResource(R.string.rate_max_note, fastest)
                else -> stringResource(R.string.rate_120_note)
            })
        }
        Panel {
            Label(stringResource(R.string.renderer))
            SegmentedChoice(listOf("OpenGL ES 2", "OpenGL ES 3"), gles - 2, {
                gles = it + 2
                preferences.edit().putInt(GamePreferences.GLES, gles).commit()
            })
            Hint(stringResource(if (gles == 3) R.string.renderer_3_note else R.string.renderer_2_note))
        }
        Panel {
            SwitchRow(
                stringResource(R.string.skip_hidden),
                skipHidden,
                {
                    skipHidden = it
                    preferences.edit().putBoolean(GamePreferences.SKIP_HIDDEN, it).commit()
                },
                if (steady) stringResource(R.string.skip_hidden_steady, stringResource(R.string.steady)) else stringResource(R.string.skip_hidden_note),
            )
        }
        Panel {
            SwitchRow(
                stringResource(R.string.no_movies),
                !movies,
                {
                    movies = !it
                    preferences.edit().putBoolean(GamePreferences.MOVIES, movies).commit()
                },
            )
        }
        MenuButton(stringResource(R.string.as_ps1), {
            scale = 1
            steady = false
            fullColour = false
            softTextures = false
            softEdges = false
            sharp = false
            softLights = false
            haze = false
            television = false
            detail = false
            distance = 1
            format = GamePreferences.FORMAT_4_3
            rate = 30
            movies = true
            preferences.edit().putInt(GamePreferences.SCALE, 1).putBoolean(GamePreferences.STEADY, false)
                .putBoolean(GamePreferences.FULL_COLOUR, false).putBoolean(GamePreferences.SOFT_TEXTURES, false)
                .putBoolean(GamePreferences.SOFT_EDGES, false)
                .putBoolean(GamePreferences.SHARP, false).putBoolean(GamePreferences.SOFT_LIGHTS, false)
                .putBoolean(GamePreferences.HAZE, false).putBoolean(GamePreferences.TELEVISION, false)
                .putBoolean(GamePreferences.DETAIL, false).putInt(GamePreferences.DISTANCE, 1)
                .putInt(GamePreferences.FORMAT, GamePreferences.FORMAT_4_3)
                .putInt(GamePreferences.RATE, 30).putBoolean(GamePreferences.MOVIES, true).commit()
        }, Modifier.fillMaxWidth())
    }
}

/* The buttons on the screen; where each of them is, is for the editor, which has the whole screen. */
@Composable
private fun TouchScreen(a: LauncherActivity, onBack: () -> Unit) {
    val preferences = remember { GamePreferences.get(a) }
    var enabled by remember(a.returned) { mutableStateOf(preferences.getBoolean(GamePreferences.TOUCH, true)) }
    var size by remember(a.returned) { mutableIntStateOf(GamePreferences.touchSize(preferences)) }
    var opacity by remember(a.returned) { mutableIntStateOf(GamePreferences.touchOpacity(preferences)) }
    ScreenFrame(stringResource(R.string.touch_settings), onBack = onBack) {
        Panel {
            SwitchRow(
                stringResource(R.string.touch_enabled),
                enabled,
                {
                    enabled = it
                    preferences.edit().putBoolean(GamePreferences.TOUCH, it).commit()
                },
                stringResource(R.string.touch_enabled_note),
            )
        }
        Panel {
            SliderRow(stringResource(R.string.touch_size), size, GamePreferences.TOUCH_SIZE_LEAST..GamePreferences.TOUCH_SIZE_MOST, { "$it%" }) {
                size = it
                preferences.edit().putInt(GamePreferences.TOUCH_SIZE, it).apply()
            }
            SliderRow(stringResource(R.string.touch_opacity), opacity, GamePreferences.TOUCH_OPACITY_LEAST..GamePreferences.TOUCH_OPACITY_MOST, { "$it%" }) {
                opacity = it
                preferences.edit().putInt(GamePreferences.TOUCH_OPACITY, it).apply()
            }
        }
        Panel {
            Label(stringResource(R.string.touch_edit))
            Hint(stringResource(R.string.touch_edit_note))
            Row(horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                MenuButton(stringResource(R.string.touch_edit_race), { a.editTouch(menu = false) }, Modifier.weight(1f))
                MenuButton(stringResource(R.string.touch_edit_menu), { a.editTouch(menu = true) }, Modifier.weight(1f))
            }
        }
    }
}

/* What the launcher's buttons are for, in the order of the menu, and before that how the game is started and played. A section can have the
 * focus: that is how a TV's remote gets down the page. */
@Composable
private fun HelpScreen(a: LauncherActivity, onBack: () -> Unit) {
    val controls = if (a.touches) R.string.help_controls else R.string.help_controls_tv
    val sections = listOf(
        R.string.help_start_title to R.string.help_start,
        R.string.help_buttons_title to R.string.help_buttons,
        R.string.help_menus_title to R.string.help_menus,
        R.string.help_pause_title to R.string.help_pause,
        R.string.help_two_title to R.string.help_two,
        R.string.controls_hub to controls,
        R.string.display_settings to R.string.help_display,
        R.string.help_better_title to R.string.help_better,
        R.string.data_settings to R.string.help_data,
        R.string.language_label to R.string.language_note,
        R.string.advanced to R.string.help_advanced,
        R.string.help_trouble_title to R.string.help_trouble,
    )
    ScreenFrame(stringResource(R.string.help), onBack = onBack) {
        sections.forEach { (title, text) ->
            Panel(Modifier.focusRim(RoundedCornerShape(20.dp)).focusable()) {
                Text(stringResource(title), color = GameColors.Gold, fontWeight = FontWeight.Bold, style = MaterialTheme.typography.titleMedium)
                Text(remember(text) { marked(a.getText(text)) }, color = GameColors.Silver, style = MaterialTheme.typography.bodyLarge, lineHeight = 24.sp)
            }
        }
    }
}

/* A text of the resources with its <b> kept. */
private fun marked(text: CharSequence): AnnotatedString = buildAnnotatedString {
    append(text.toString())
    if (text is Spanned)
        for (span in text.getSpans(0, text.length, StyleSpan::class.java))
            if (span.style == Typeface.BOLD)
                addStyle(SpanStyle(fontWeight = FontWeight.Bold), text.getSpanStart(span), text.getSpanEnd(span))
}

@Composable
private fun AdvancedScreen(a: LauncherActivity, onBack: () -> Unit) {
    val preferences = remember { GamePreferences.get(a) }
    var showFps by remember { mutableStateOf(preferences.getBoolean(GamePreferences.SHOW_FPS, false)) }
    var debug by remember { mutableStateOf(preferences.getBoolean(GamePreferences.DEBUG, false)) }
    var checks by remember { mutableStateOf(preferences.getBoolean(GamePreferences.UPDATE_CHECK, true)) }
    LaunchedEffect(Unit) { a.updateNotice = null }
    ScreenFrame(stringResource(R.string.advanced), onBack = onBack) {
        Panel {
            Label(stringResource(R.string.update_section))
            Hint(stringResource(R.string.update_version, a.versionLabel()))
            SwitchRow(
                stringResource(R.string.update_check_at_start),
                checks,
                {
                    checks = it
                    preferences.edit().putBoolean(GamePreferences.UPDATE_CHECK, it).commit()
                },
                stringResource(R.string.update_check_note),
            )
            MenuButton(stringResource(R.string.update_check_now), { a.checkForUpdate(true) }, Modifier.fillMaxWidth())
            a.updateNotice?.let { Hint(it, color = GameColors.Gold) }
            UpdateOffer(a)
        }
        Panel {
            SwitchRow(
                stringResource(R.string.show_fps),
                showFps,
                {
                    showFps = it
                    preferences.edit().putBoolean(GamePreferences.SHOW_FPS, it).commit()
                },
                stringResource(R.string.show_fps_note),
            )
        }
        Panel {
            SwitchRow(
                stringResource(R.string.debug),
                debug,
                {
                    debug = it
                    preferences.edit().putBoolean(GamePreferences.DEBUG, it).commit()
                },
                stringResource(R.string.debug_note),
            )
            Hint(stringResource(R.string.debug_file))
        }
    }
}
