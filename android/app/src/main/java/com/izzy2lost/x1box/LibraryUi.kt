package com.izzy2lost.x1box

import android.app.Activity
import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.view.View
import android.view.ViewGroup
import androidx.core.content.ContextCompat
import com.google.android.material.card.MaterialCardView

/**
 * The library's look: how much room its header takes, whether covers carry
 * their names, and the black theme for OLED screens. Set in Settings
 * (Library), saved as soon as they change.
 */
object LibraryUi {
  private const val PREFS = "x1box_prefs"
  private const val KEY_LAYOUT = "library_layout"
  private const val KEY_TITLES = "library_show_titles"
  private const val KEY_THEME = "ui_theme"

  const val LAYOUT_AUTO = "auto"
  const val LAYOUT_COMPACT = "compact"
  const val LAYOUT_FULL = "full"
  const val THEME_DEFAULT = "default"
  const val THEME_OLED = "oled"

  /* Below this the full header and a carousel cover don't both fit: landscape phones, 4:3 handhelds. */
  private const val COMPACT_HEIGHT_DP = 560

  private fun prefs(context: Context) = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE)

  fun layout(context: Context): String =
    prefs(context).getString(KEY_LAYOUT, LAYOUT_AUTO) ?: LAYOUT_AUTO

  fun setLayout(context: Context, value: String) = prefs(context).edit().putString(KEY_LAYOUT, value).apply()

  fun isCompact(context: Context): Boolean = when (layout(context)) {
    LAYOUT_COMPACT -> true
    LAYOUT_FULL -> false
    else -> context.resources.configuration.screenHeightDp in 1 until COMPACT_HEIGHT_DP
  }

  fun showTitles(context: Context): Boolean = prefs(context).getBoolean(KEY_TITLES, true)

  fun setShowTitles(context: Context, value: Boolean) = prefs(context).edit().putBoolean(KEY_TITLES, value).apply()

  fun theme(context: Context): String = prefs(context).getString(KEY_THEME, THEME_DEFAULT) ?: THEME_DEFAULT

  fun setTheme(context: Context, value: String) = prefs(context).edit().putString(KEY_THEME, value).apply()

  fun isOled(context: Context): Boolean = theme(context) == THEME_OLED

  /**
   * The OLED theme over a screen already inflated: pure black behind
   * everything and on its cards, keeping their green outline. Layouts name
   * their colours directly, so they are swapped here rather than by a
   * theme. Call again on views added later.
   */
  fun applyTheme(activity: Activity) {
    if (!isOled(activity)) return
    activity.window.decorView.setBackgroundColor(Color.BLACK)
    val content = activity.findViewById<ViewGroup>(android.R.id.content) ?: return
    for (i in 0 until content.childCount) {
      content.getChildAt(i).setBackgroundColor(Color.BLACK)
    }
    applyTheme(content)
  }

  fun applyTheme(view: View) {
    if (!isOled(view.context)) return
    blacken(
      view,
      ContextCompat.getColor(view.context, R.color.xemu_surface),
      ContextCompat.getColor(view.context, R.color.xemu_surface_variant),
    )
  }

  private fun blacken(view: View, surface: Int, surfaceVariant: Int) {
    if (view is MaterialCardView) {
      when (view.cardBackgroundColor.defaultColor) {
        surface -> view.setCardBackgroundColor(ColorStateList.valueOf(Color.BLACK))
        surfaceVariant -> view.setCardBackgroundColor(ColorStateList.valueOf(OLED_RAISED))
      }
    }
    if (view is ViewGroup) {
      for (i in 0 until view.childCount) blacken(view.getChildAt(i), surface, surfaceVariant)
    }
  }

  private val OLED_RAISED = Color.rgb(0x0A, 0x0D, 0x0A)
}
