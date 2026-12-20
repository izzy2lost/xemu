package com.izzy2lost.x1box

import android.content.Context
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import com.izzy2lost.x1box.ControllerRemap.Source

/**
 * Emulator hotkeys on the physical controller: each action is one button or a
 * combination of up to three, matched before the press reaches the game. They
 * match the pad's own buttons, not the remapped Xbox inputs, and are shared by
 * both cores; an activity offers only the actions it can carry out.
 */
object ControllerHotkeys {

  enum class Action(val key: String, val label: Int) {
    MENU("menu", R.string.hotkey_menu),
    SAVE_STATE("save_state", R.string.hotkey_save_state),
    LOAD_STATE("load_state", R.string.hotkey_load_state),
    NEXT_SLOT("next_slot", R.string.hotkey_next_slot),
    PREVIOUS_SLOT("previous_slot", R.string.hotkey_previous_slot),
    FAST_FORWARD("fast_forward", R.string.hotkey_fast_forward),
    EXIT_GAME("exit_game", R.string.hotkey_exit_game),
  }

  const val MAX_BUTTONS = 3
  const val SLOTS = 10

  private const val PREFS = "controller_remap"
  private const val KEY_HOTKEYS = "hotkeys"
  private const val KEY_SLOT = "hotkey_slot"

  /*
   * A hotkey button is an Int: a pad button's Source.sdlCode, or RAW_KEY
   * plus an Android keycode for a key SDL has no gamepad button for (a
   * handheld's extra buttons, BUTTON_1..16, C/Z), so those bind too.
   *
   * KEYCODE_BACK is its own key here: handhelds have a Back button beside
   * Select, and both reach the game as Xbox Back. A combination saved
   * before this with "Back / Select" (Source.BACK) still matches either.
   */
  const val RAW_KEY = 1000

  private val RESERVED_KEYS = setOf(
    KeyEvent.KEYCODE_UNKNOWN,
    KeyEvent.KEYCODE_VOLUME_UP,
    KeyEvent.KEYCODE_VOLUME_DOWN,
    KeyEvent.KEYCODE_VOLUME_MUTE,
    KeyEvent.KEYCODE_POWER,
    KeyEvent.KEYCODE_HOME,
    KeyEvent.KEYCODE_APP_SWITCH,
  )

  /** What a press of [keyCode] is recorded as when binding, or null if it can't be bound. */
  fun bindCode(keyCode: Int): Int? = when {
    keyCode == KeyEvent.KEYCODE_BACK -> RAW_KEY + keyCode
    else -> Source.fromKeyCode(keyCode)?.sdlCode
      ?: if (keyCode in RESERVED_KEYS || keyCode < 0) null else RAW_KEY + keyCode
  }

  /** Every code a press of [keyCode] satisfies in a saved combination. */
  fun heldCodes(keyCode: Int): List<Int> {
    val code = bindCode(keyCode) ?: return emptyList()
    return if (keyCode == KeyEvent.KEYCODE_BACK) listOf(code, Source.BACK.sdlCode) else listOf(code)
  }

  private fun isValidCode(code: Int): Boolean =
    code >= RAW_KEY || (Source.fromSdlCode(code) ?: Source.NONE) != Source.NONE

  fun codeLabel(code: Int): String {
    if (code < RAW_KEY) return Source.fromSdlCode(code)?.label ?: Source.NONE.label
    val keyCode = code - RAW_KEY
    if (keyCode == KeyEvent.KEYCODE_BACK) return "Back button"
    return KeyEvent.keyCodeToString(keyCode).removePrefix("KEYCODE_").replace('_', ' ')
      .lowercase().replaceFirstChar { it.uppercase() }
  }

  /** Stored as "action=code+code;…". */
  fun load(context: Context): MutableMap<Action, List<Int>> {
    val map = mutableMapOf<Action, List<Int>>()
    context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
      .getString(KEY_HOTKEYS, null)
      ?.split(';')
      ?.forEach { entry ->
        val action = Action.entries.firstOrNull { it.key == entry.substringBefore('=') } ?: return@forEach
        val combo = entry.substringAfter('=', "").split('+')
          .mapNotNull { it.toIntOrNull() }
          .filter(::isValidCode)
        if (combo.isNotEmpty()) map[action] = combo
      }
    return map
  }

  fun save(context: Context, map: Map<Action, List<Int>>) {
    val value = map.filterValues { it.isNotEmpty() }.entries
      .joinToString(";") { (action, combo) -> action.key + "=" + combo.joinToString("+") }
    context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
      .apply { if (value.isEmpty()) remove(KEY_HOTKEYS) else putString(KEY_HOTKEYS, value) }
      .apply()
  }

  fun label(combo: List<Int>?): String =
    if (combo.isNullOrEmpty()) Source.NONE.label else combo.joinToString(" + ", transform = ::codeLabel)

  /** The savestate slot Save and Load state use, 1..[SLOTS]. */
  fun slot(context: Context): Int =
    context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getInt(KEY_SLOT, 1).coerceIn(1, SLOTS)

  /** Steps the slot by [delta], wrapping, and returns the new one. */
  fun stepSlot(context: Context, delta: Int): Int {
    val next = Math.floorMod(slot(context) - 1 + delta, SLOTS) + 1
    context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putInt(KEY_SLOT, next).apply()
    return next
  }

  /**
   * Watches the pad and runs [onAction] when a combination completes. The
   * press that completes it (and its release) never reaches the game; the
   * buttons held before it already did, as with Start + Select. A hotkey of
   * one button takes that button from the game. Analog triggers that send no
   * L2/R2 keys count as held, but can't be withheld.
   */
  class Matcher(
    private var bindings: Map<Action, List<Int>>,
    private val onAction: (Action) -> Unit,
  ) {
    private val held = HashSet<Int>()
    private val swallowed = HashSet<Int>()

    fun setBindings(map: Map<Action, List<Int>>) {
      bindings = map.toMap()
      reset()
    }

    /** Forget what is held: the window lost focus, so the releases go elsewhere. */
    fun reset() {
      held.clear()
      swallowed.clear()
    }

    /** True when the event belongs to a hotkey and must not reach the game. */
    fun onKey(event: KeyEvent): Boolean {
      if (bindings.isEmpty()) return false
      val codes = heldCodes(event.keyCode)
      if (codes.isEmpty()) return false
      val key = codes.first()
      return when (event.action) {
        KeyEvent.ACTION_DOWN -> {
          if (key in swallowed) return true
          if (event.repeatCount != 0) return false
          if (!press(codes)) return false
          swallowed += key
          true
        }
        KeyEvent.ACTION_UP -> {
          held.removeAll(codes.toSet())
          swallowed.remove(key)
        }
        else -> false
      }
    }

    /** Analog triggers; always passed on to the game. */
    fun onMotion(event: MotionEvent) {
      if (bindings.isEmpty()) return
      if ((event.source and InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK) return
      trigger(Source.LEFT_TRIGGER.sdlCode, maxOf(event.getAxisValue(MotionEvent.AXIS_LTRIGGER), event.getAxisValue(MotionEvent.AXIS_BRAKE)))
      trigger(Source.RIGHT_TRIGGER.sdlCode, maxOf(event.getAxisValue(MotionEvent.AXIS_RTRIGGER), event.getAxisValue(MotionEvent.AXIS_GAS)))
    }

    private fun trigger(code: Int, value: Float) {
      if (value > TRIGGER_PRESS) {
        if (code !in held) press(listOf(code))
      } else if (value < TRIGGER_RELEASE && code !in swallowed) {
        held -= code
      }
    }

    /** Adds [codes] to the held set; true when that completed a combination. */
    private fun press(codes: List<Int>): Boolean {
      held += codes
      // The longest match wins, so Select + R1 beats a lone R1.
      val hit = bindings.entries
        .filter { (_, combo) -> combo.any { it in codes } && held.containsAll(combo) }
        .maxByOrNull { it.value.size }
        ?: return false
      onAction(hit.key)
      return true
    }
  }

  const val TRIGGER_PRESS = 0.6f
  const val TRIGGER_RELEASE = 0.3f
}
