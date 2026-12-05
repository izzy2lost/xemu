/*
 * The built-in trainers: the Xbox scene's .etm/.xbtf cheat files (EvolutionX, XBMC4Xbox),
 * as xbased collects and runs them (https://github.com/crazyriddler/xbased, cheats/ and
 * native/core/xcheat.c, GPLv3 or later; see android/hakux/core/COPYING).
 */
package com.izzy2lost.x1box.hakux

import android.content.Context
import android.util.Log
import java.io.File

/** One trainer file of assets/hakux/trainers: its options' labels, the builds it patches (empty: any). */
data class HakuxTrainer(
  val path: String,
  val name: String,
  val titleIds: List<Long>,
  val builds: List<Long>,
  val labels: List<String>,
)

/** A trainer's option as the dialog lists it. */
data class HakuxTrainerOption(val trainer: HakuxTrainer, val index: Int) {
  val label: String get() = trainer.labels[index]
}

/**
 * The game's trainers and the options turned on, per disc release:
 * files/hakux/trainers/<gameKey>.on, a line a trainer, "<path>\t<states>" (a 0 or 1 an
 * option). A trainer runs once before the game's entry point, so a change takes the
 * game's next start.
 */
class HakuxTrainerStore(private val context: Context, gameKey: String) {
  private val dir = File(context.filesDir, "hakux/trainers")
  private val file = File(dir, "$gameKey.on")

  /** States by trainer path ("0110"), only the trainers with something on. */
  fun states(): Map<String, String> =
    if (!file.isFile) emptyMap()
    else file.readLines().mapNotNull { line ->
      val tab = line.lastIndexOf('\t')
      if (tab <= 0) null else line.substring(0, tab) to line.substring(tab + 1)
    }.filter { '1' in it.second }.toMap()

  fun set(option: HakuxTrainerOption, on: Boolean) {
    val all = states().toMutableMap()
    val t = option.trainer
    val old = all[t.path].orEmpty()
    val now = CharArray(t.labels.size) { i ->
      if (i == option.index) (if (on) '1' else '0') else if (old.getOrNull(i) == '1') '1' else '0'
    }.concatToString()
    if ('1' in now) all[t.path] = now else all.remove(t.path)
    dir.mkdirs()
    file.writeText(all.entries.joinToString("") { "${it.key}\t${it.value}\n" })
  }

  fun isOn(option: HakuxTrainerOption): Boolean = states()[option.trainer.path]?.getOrNull(option.index) == '1'

  /**
   * The core's "xcheat=<file>|<states>" arguments (hakux/core/native/core/xcheat.h): each
   * trainer with an option on copied out of the APK, at most the core's 8.
   */
  fun launchArgs(): List<String> {
    val run = File(dir, "run").apply { deleteRecursively(); mkdirs() }
    return states().entries.take(MAX_RUN).mapIndexedNotNull { i, (path, states) ->
      val ext = path.substringAfterLast('.').lowercase()
      val out = File(run, "$i.$ext")
      runCatching {
        context.assets.open("$ASSET_DIR/$path").use { src -> out.outputStream().use { src.copyTo(it) } }
        "xcheat=${out.absolutePath}|$states"
      }.onFailure { Log.w(TAG, "trainer $path: ${it.message}") }.getOrNull()
    }
  }

  companion object {
    private const val TAG = "HakuxTrainers"
    private const val ASSET_DIR = "hakux/trainers"
    private const val MAX_RUN = 8

    @Volatile private var index: List<HakuxTrainer>? = null

    /** index.tsv (android/hakux/tools/trainer_index.c): path, title, title IDs, builds, labels. */
    private fun index(context: Context): List<HakuxTrainer> = index ?: synchronized(this) {
      index ?: runCatching {
        context.assets.open("$ASSET_DIR/index.tsv").bufferedReader().readLines().mapNotNull { line ->
          val f = line.split('\t')
          if (f.size < 5) return@mapNotNull null
          fun hexes(s: String) = s.split(',').mapNotNull { it.trim().toLongOrNull(16) }
          HakuxTrainer(f[0], f[1].trim(), hexes(f[2]).filter { it != 0L }, hexes(f[3]), f.drop(4).map { it.trim() })
        }
      }.onFailure { Log.e(TAG, "index: ${it.message}") }.getOrDefault(emptyList()).also { index = it }
    }

    /**
     * The options for this disc: the trainers made for its title, and of them the ones that
     * name its build when any do (the others patch another release's code), as xbased lists
     * them; a trainer left out still shows while something of it is on, to turn it off.
     * The trainer with the most options first, an option another trainer already gave once.
     */
    fun optionsFor(context: Context, titleId: Long, buildTime: Long, on: Map<String, String>): List<HakuxTrainerOption> {
      fun rank(t: HakuxTrainer) = when {
        t.builds.isEmpty() -> 1
        buildTime != 0L && buildTime in t.builds -> 2
        else -> 0
      }
      val mine = index(context).filter { titleId in it.titleIds && it.labels.isNotEmpty() }
      val best = mine.maxOfOrNull(::rank) ?: return emptyList()
      val shown = mine.filter { rank(it) == best || it.path in on }
        .sortedWith(compareByDescending<HakuxTrainer> { rank(it) }.thenByDescending { it.labels.size })
      val seen = HashSet<String>()
      val out = mutableListOf<HakuxTrainerOption>()
      for (t in shown) {
        t.labels.forEachIndexed { i, label ->
          val o = HakuxTrainerOption(t, i)
          if (seen.add(label.lowercase()) || on[t.path]?.getOrNull(i) == '1') out += o
        }
      }
      return out
    }
  }
}
