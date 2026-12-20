package com.izzy2lost.x1box

import com.izzy2lost.x1box.cloud.CloudSaveJob
import com.izzy2lost.x1box.cloud.CloudSaves

import android.content.res.Configuration
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.PorterDuff
import android.net.Uri
import android.os.Bundle
import android.os.ParcelFileDescriptor
import android.text.SpannableStringBuilder
import android.text.Spanned
import android.text.method.LinkMovementMethod
import android.text.style.ClickableSpan
import android.os.Handler
import android.os.Looper
import android.text.Editable
import android.text.TextWatcher
import android.view.KeyEvent
import android.view.LayoutInflater
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.PopupMenu
import androidx.core.widget.NestedScrollView
import coil.imageLoader
import org.json.JSONObject
import android.view.View
import android.view.ViewGroup
import android.view.animation.DecelerateInterpolator
import android.widget.BaseAdapter
import android.widget.ImageButton
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ListView
import android.widget.ProgressBar
import android.widget.Space
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.documentfile.provider.DocumentFile
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.LinearSnapHelper
import androidx.recyclerview.widget.RecyclerView
import androidx.swiperefreshlayout.widget.SwipeRefreshLayout
import coil.dispose
import coil.load
import com.google.android.material.button.MaterialButton
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.ArrayDeque
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors

class GameLibraryActivity : AppCompatActivity() {
  companion object {
    const val EXTRA_RESTART_LAST_GAME = "com.izzy2lost.x1box.extra.RESTART_LAST_GAME"
    /** A disc URI the hakuX core couldn't run: start it in xemu (the user chose to). */
    const val EXTRA_RETRY_IN_XEMU = "com.izzy2lost.x1box.extra.RETRY_IN_XEMU"
    /** With EXTRA_RETRY_IN_XEMU: the game's library path, to set it to xemu from now on. */
    const val EXTRA_RETRY_GAME_PATH = "com.izzy2lost.x1box.extra.RETRY_GAME_PATH"
    private const val COVER_FOCUS_SCALE = 1.06f
    private const val COVER_FOCUS_ANIM_MS = 120L
    /* Below this many games a looping carousel shows the same cover twice. */
    private const val CAROUSEL_MIN_LOOP_SIZE = 4
    private const val CAROUSEL_CENTER_SCALE = 1.12f
    private const val CAROUSEL_SIDE_SCALE = 0.72f
    /* Side covers are darkened, not faded, so overlapping ones stay opaque. */
    private const val CAROUSEL_SIDE_BRIGHTNESS = 0.42f
    private const val CAROUSEL_SIDE_TILT_DEGREES = 28f
    private const val CAROUSEL_CENTER_SCROLL_MS = 260
    private const val SNAPSHOT_PREVIEW_HEADER_SIZE = 12
    private const val TOTAL_SNAPSHOT_SLOTS = 10
    private const val XDVDFS_SECTOR_SIZE = 2048L
    private const val XDVDFS_VOLUME_DESCRIPTOR_OFFSET = 32L * XDVDFS_SECTOR_SIZE
    private const val XDVDFS_VOLUME_DESCRIPTOR_SIZE = 0x800
    private const val XDVDFS_TRAILING_MAGIC_OFFSET = 0x7EC
    private const val XDVDFS_XGD1_OFFSET = 405_798_912L
    private const val XDVDFS_XGD2_OFFSET = 265_879_552L
    private const val XDVDFS_XGD3_OFFSET = 34_078_720L
    private val XDVDFS_VOLUME_MAGIC = "MICROSOFT*XBOX*MEDIA".toByteArray(Charsets.US_ASCII)
    private const val COVER_TREE_URL = "https://api.github.com/repos/izzy2lost/X1_Covers/git/trees/main"
    private val XDVDFS_IMAGE_OFFSETS =
      longArrayOf(0L, XDVDFS_XGD1_OFFSET, XDVDFS_XGD2_OFFSET, XDVDFS_XGD3_OFFSET)
  }

  private enum class DiscImageFormat {
    OTHER,
    XISO,
    REGULAR_ISO,
    UNKNOWN_ISO,
    /* A MAME CHD: both cores read the image inside (x1box_chd.c) */
    CHD,
    /* CCI, CSO or ZSO: both cores read the image inside (x1box_disc.c) */
    COMPRESSED,
    /* name.1.iso, name.2.iso ...: listed once, never offered for conversion */
    SPLIT,
  }

  private enum class LibraryViewMode {
    LIST,
    GRID,
    CAROUSEL,
  }

  private enum class GameContextAction {
    PER_GAME_SETTINGS,
    CHANGE_COVER,
    COMPRESS_CHD,
    DELETE_GAME,
  }

  private data class GameEntry(
    val title: String,
    val uri: Uri,
    val relativePath: String,
    val sizeBytes: Long,
    val discImageFormat: DiscImageFormat,
    /* From the image's default.xbe: the certificate's name and the title image. */
    val xbeTitle: String? = null,
    val xbeIcon: File? = null,
    /* the certificate's title id (cloud saves, CloudSaves), 0 when unknown */
    val titleId: Long = 0,
  )

  private data class CoverEntry(
    val collapsed: String,
    val tokens: Set<String>,
    val numericTokens: Set<String>,
    val url: String
  )

  private data class SnapshotSlotPreview(
    val slot: Int,
    val slotLabel: String,
    val gameTitle: String,
    val thumbnail: Bitmap?,
  )

  private val prefs by lazy { getSharedPreferences("x1box_prefs", MODE_PRIVATE) }
  // "bin" is the Sega Chihiro netboot image: unpacked on first launch and
  // started as a Chihiro (launchGame).
  private val gameExts = setOf("iso", "xiso", "cso", "cci", "zso", "bin", "chd")
  private val titleStopWords = setOf("the", "a", "an", "and", "of", "for", "in", "on", "to")
  private val coverRepoBaseUrl = "https://raw.githubusercontent.com/izzy2lost/X1_Covers/main/"
  private val boxArtCache = ConcurrentHashMap<String, String>()
  private val boxArtMisses = ConcurrentHashMap.newKeySet<String>()
  private val persistedCoverWrites = ConcurrentHashMap.newKeySet<String>()
  private val coverIndex = ConcurrentHashMap<String, String>()
  private val coverCollapsedIndex = ConcurrentHashMap<String, String>()
  /*
   * A cover's collapsed title by its main title, the part before " - " or
   * ":": "halo" to "halocombatevolved". An XBE certificate often carries only
   * that. A main title more than one game shares maps to "".
   */
  private val coverMainTitleIndex = HashMap<String, String>()
  /*
   * Bridges what a Chihiro image calls itself to the cover named after the
   * release: boot.id says "CrazyTaxi HighRoller" and "OutRun2", the covers
   * are "Crazy Taxi 3 High Roller" and "Outrun 2". Also catches a dump
   * whose boot.id cannot be read, where the filename is all we have. Keys
   * are collapsed (lowercase, alphanumerics only), so "CT3", "ct-3" and
   * "ct 3" all land on the same entry.
   *
   * Consulted only for Chihiro entries, which matters where an arcade title
   * shares a name with its Xbox port: OutRun 2 and Crazy Taxi 3 exist in
   * both, and a disc image should still get the Xbox box art.
   */
  private val chihiroCoverAliases: Map<String, List<String>> = mapOf(
    "Crazy Taxi 3 High Roller.png" to listOf(
      "ct3", "ctx3", "crazytaxi3", "crazytaxi3highroller",
      "crazytaxihighroller"
    ),
    "Ghost Squad.png" to listOf("gsquad", "ghostsquad", "ghostsquadevolution"),
    "Ollie King.png" to listOf("ollie", "ollieking"),
    "Outrun 2.png" to listOf("outr2", "outrun2", "or2"),
    "The House Of The Dead 3.png" to listOf(
      "hotd3", "hod3", "houseofthedead3", "thehouseofthedead3"
    ),
    "Virtua Cop 3.png" to listOf("vcop3", "vc3", "virtuacop3"),
  )
  private val chihiroCoverIndex = ConcurrentHashMap<String, String>()
  /* Titles read out of Chihiro images, keyed by uri + size. */
  private val chihiroTitleCache = ConcurrentHashMap<String, String>()
  private val xbeMetadataCache by lazy { XbeMetadataCache(this) }
  private val coverEntries = ArrayList<CoverEntry>()
  private val coverIndexLock = Any()
  private val discFormatCacheLock = Any()
  private val discFormatCache = HashMap<String, DiscImageFormat>()
  private val coverPersistenceExecutor = Executors.newSingleThreadExecutor()
  @Volatile private var coverIndexLoaded = false
  @Volatile private var discFormatCacheLoaded = false
  @Volatile private var discFormatCacheDirty = false

  private lateinit var loadingSpinner: ProgressBar
  private lateinit var convertProgressBar: ProgressBar
  private lateinit var loadingText: TextView
  private lateinit var emptyText: TextView
  private lateinit var gamesListContainer: LinearLayout
  private lateinit var gamesGridContainer: LinearLayout
  private lateinit var btnBootDashboard: MaterialButton
  private lateinit var btnSettings: ImageButton
  private lateinit var btnSnapshots: MaterialButton
  private lateinit var btnConvertIso: MaterialButton
  private lateinit var btnAbout: ImageButton
  private lateinit var btnViewList: MaterialButton
  private lateinit var btnViewGrid: MaterialButton
  private lateinit var btnViewCarousel: MaterialButton
  private lateinit var gamesCarousel: RecyclerView
  private lateinit var carouselLayoutManager: LinearLayoutManager
  private val carouselSnapHelper = LinearSnapHelper()

  private var gamesFolderUri: Uri? = null
  private var scanGeneration = 0
  private var currentGames: List<GameEntry> = emptyList()
  private var viewMode = LibraryViewMode.LIST
  private var carouselAdapter: CarouselAdapter? = null
  /* Which game sits in the middle of the carousel, so a rescan keeps it there. */
  private var carouselCenteredUri: String? = null
  private var boxArtLookupEnabled = true
  @Volatile private var isConvertingIso = false

  /* Search (#92): the games shown are the ones matching every word typed. */
  private lateinit var searchRow: View
  private lateinit var searchField: EditText
  private lateinit var searchCount: TextView
  private var searchQuery = ""
  private val searchHandler = Handler(Looper.getMainLooper())
  private val applySearch = Runnable { renderGames() }

  /* LibraryUi's options as this screen last laid itself out. */
  private var compactLayout = false
  private var showCoverTitles = true
  private var uiTheme = LibraryUi.THEME_DEFAULT
  private lateinit var libraryScroll: NestedScrollView
  /* The cover file names in the index, for Choose box art. */
  private val coverFileNames = ArrayList<String>()

  private val pickGamesFolder =
    registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
      if (uri != null) {
        persistUriPermission(uri)
        gamesFolderUri = uri
        prefs.edit().putString("gamesFolderUri", uri.toString()).apply()
        boxArtCache.clear()
        boxArtMisses.clear()
        loadGames()
      }
    }

  private var pendingCustomCoverGame: GameEntry? = null
  private val pickCustomCover =
    registerForActivityResult(ActivityResultContracts.GetContent()) { uri ->
      val game = pendingCustomCoverGame ?: return@registerForActivityResult
      pendingCustomCoverGame = null
      if (uri != null) {
        saveCustomCover(game, uri)
      }
    }

  private var exitDialog: androidx.appcompat.app.AlertDialog? = null

  /* A Chihiro game for the xemu core, waiting on the files it still needs
   * (ChihiroFiles): each picked in turn, then the game starts. */
  private var pendingChihiroLaunch: (() -> Unit)? = null
  private val pickChihiroFile =
    registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
      val launch = pendingChihiroLaunch ?: return@registerForActivityResult
      if (uri == null) {
        pendingChihiroLaunch = null
        return@registerForActivityResult
      }
      val bios = ChihiroFiles.installedBios(this) == null
      val ok = if (bios) ChihiroFiles.installBios(this, uri) else ChihiroFiles.installMbRom(this, uri)
      if (!ok) {
        pendingChihiroLaunch = null
        Toast.makeText(
          this,
          if (bios) R.string.settings_chihiro_bios_invalid else R.string.settings_chihiro_mbrom_invalid,
          Toast.LENGTH_LONG,
        ).show()
        return@registerForActivityResult
      }
      pickNextChihiroFile(launch)
    }

  /** Starts [launch] once the xemu core has the Chihiro files, asking for the missing ones first. */
  private fun withChihiroFiles(launch: () -> Unit) {
    val missing = ChihiroFiles.missingForXemu(this)
    if (missing.isEmpty()) {
      launch()
      return
    }
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.chihiro_missing_title)
      .setMessage(getString(R.string.chihiro_missing_message, missing.joinToString("\n") { getString(it) }))
      .setPositiveButton(R.string.chihiro_missing_add) { _, _ -> pickNextChihiroFile(launch) }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun pickNextChihiroFile(launch: () -> Unit) {
    val missing = ChihiroFiles.missingForXemu(this)
    if (missing.isEmpty()) {
      pendingChihiroLaunch = null
      launch()
      return
    }
    pendingChihiroLaunch = launch
    val bios = missing.first() == R.string.chihiro_missing_bios
    Toast.makeText(this, if (bios) R.string.chihiro_pick_bios else R.string.chihiro_pick_mbrom, Toast.LENGTH_SHORT)
      .show()
    pickChihiroFile.launch(arrayOf("application/octet-stream", "*/*"))
  }

  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)
    OrientationLocker(this).enable()
    setContentView(R.layout.activity_game_library)
    EdgeToEdgeHelper.enable(this)
    EdgeToEdgeHelper.applySystemBarPadding(findViewById(R.id.library_scroll))
    registerExitConfirmation()

    // a recreated library (rotation) must not start the retry again
    if (tryRestartLastGameFromIntent() || (savedInstanceState == null && tryRetryInXemuFromIntent())) {
      return
    }

    loadingSpinner = findViewById(R.id.library_loading)
    convertProgressBar = findViewById(R.id.library_convert_progress)
    loadingText = findViewById(R.id.library_loading_text)
    emptyText = findViewById(R.id.library_empty_text)
    gamesListContainer = findViewById(R.id.library_games_container)
    gamesGridContainer = findViewById(R.id.library_games_grid_container)
    btnBootDashboard = findViewById(R.id.btn_boot_dashboard)
    btnSettings = findViewById(R.id.btn_settings)
    btnSnapshots = findViewById(R.id.btn_snapshots)
    btnConvertIso = findViewById(R.id.btn_convert_iso)
    btnAbout = findViewById(R.id.btn_library_about)
    btnViewList = findViewById(R.id.btn_view_list)
    btnViewGrid = findViewById(R.id.btn_view_grid)
    btnViewCarousel = findViewById(R.id.btn_view_carousel)
    gamesCarousel = findViewById(R.id.library_games_carousel)
    libraryScroll = findViewById(R.id.library_scroll)
    searchRow = findViewById(R.id.library_search_row)
    searchField = findViewById(R.id.library_search_field)
    searchCount = findViewById(R.id.library_search_count)
    btnViewList.isCheckable = true
    btnViewGrid.isCheckable = true
    btnViewCarousel.isCheckable = true
    carouselCenteredUri = prefs.getString("library_carousel_uri", null)
    setupCarousel()

    gamesFolderUri = prefs.getString("gamesFolderUri", null)?.let(Uri::parse)
    viewMode = prefs.getString("library_view_mode", null)
      ?.let { name -> LibraryViewMode.entries.firstOrNull { it.name == name } }
      ?: if (prefs.getBoolean("library_cover_grid", false)) LibraryViewMode.GRID else LibraryViewMode.LIST
    boxArtLookupEnabled = true
    prefs.edit().putBoolean("library_box_art_lookup", true).apply()

    syncDisplayModeUi()

    btnBootDashboard.setOnClickListener {
      if (isConvertingIso) {
        Toast.makeText(this, getString(R.string.library_convert_busy), Toast.LENGTH_SHORT).show()
        return@setOnClickListener
      }
      launchDashboard()
    }
    btnSettings.setOnClickListener {
      startActivity(Intent(this, SettingsActivity::class.java))
    }
    findViewById<View>(R.id.btn_library_saves).setOnClickListener {
      startActivity(Intent(this, SaveManagerActivity::class.java))
    }
    findViewById<View>(R.id.btn_library_refresh).setOnClickListener { showRefreshMenu(it) }
    findViewById<SwipeRefreshLayout>(R.id.library_refresh).setOnRefreshListener { refreshLibrary() }
    btnSnapshots.setOnClickListener {
      showSnapshotStartupPicker()
    }
    btnConvertIso.setOnClickListener {
      showIsoConversionPicker()
    }
    btnAbout.setOnClickListener {
      showAboutDialog()
    }
    btnViewList.setOnClickListener { setDisplayMode(LibraryViewMode.LIST) }
    btnViewGrid.setOnClickListener { setDisplayMode(LibraryViewMode.GRID) }
    btnViewCarousel.setOnClickListener { setDisplayMode(LibraryViewMode.CAROUSEL) }
    setupSearch()
    setupCompactHeader()
    applyLibraryLayout()
    LibraryUi.applyTheme(this)
    uiTheme = LibraryUi.theme(this)
    updateConvertButtonState()

    if (!isFolderReady(gamesFolderUri)) {
      Toast.makeText(this, getString(R.string.setup_pick_disc), Toast.LENGTH_SHORT).show()
      pickGamesFolder.launch(gamesFolderUri)
      return
    }

    loadGames()
  }

  override fun onResume() {
    super.onResume()
    if (HakuxHddSync.pending(this)) {
      // back from a hakuX run: its saves into the image (the save manager's, xemu's)
      HakuxHddSync.async({ HakuxHddSync.importAfterRun(this) }) {}
    }
    // back from a game: its saves to the cloud once it has exited (CloudSaveJob waits)
    CloudSaveJob.schedule(this)
    OrientationLocker(this).enable()
    // the theme, layout or cover names changed in Settings (Library)
    if (::libraryScroll.isInitialized) {
      if (LibraryUi.theme(this) != uiTheme) {
        recreate()
        return
      }
      if (LibraryUi.isCompact(this) != compactLayout || LibraryUi.showTitles(this) != showCoverTitles) {
        applyLibraryLayout()
        renderGames()
      }
    }
    // the games folder changed in Settings (its Files section)
    if (prefs.getString("gamesFolderUri", null) != gamesFolderUri?.toString()) {
      refreshLibrary()
    }
  }

  // ---------------------------------------------------------------- search

  private fun setupSearch() {
    findViewById<View>(R.id.btn_library_search).setOnClickListener { toggleSearch() }
    findViewById<View>(R.id.btn_library_search_close).setOnClickListener { closeSearch() }
    searchField.addTextChangedListener(object : TextWatcher {
      override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
      override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
      override fun afterTextChanged(s: Editable?) {
        val query = s?.toString().orEmpty()
        if (query == searchQuery) return
        searchQuery = query
        /* Every cover is laid out again: wait for a pause in the typing. */
        searchHandler.removeCallbacks(applySearch)
        searchHandler.postDelayed(applySearch, 180L)
      }
    })
    searchField.setOnEditorActionListener { _, actionId, event ->
      val enter = actionId == EditorInfo.IME_ACTION_SEARCH ||
        actionId == EditorInfo.IME_ACTION_DONE ||
        (event?.keyCode == KeyEvent.KEYCODE_ENTER && event.action == KeyEvent.ACTION_DOWN)
      if (!enter) return@setOnEditorActionListener false
      renderGames()
      hideKeyboard()
      /* after the games just laid out are on screen */
      libraryScroll.post { libraryScroll.post { focusFirstGame() } }
      true
    }
  }

  private fun toggleSearch() {
    if (searchRow.visibility == View.VISIBLE) closeSearch() else openSearch()
  }

  private fun openSearch() {
    searchRow.visibility = View.VISIBLE
    searchField.requestFocus()
    searchField.setSelection(searchField.text.length)
    libraryScroll.smoothScrollTo(0, 0)
    searchField.post {
      getSystemService(InputMethodManager::class.java)
        ?.showSoftInput(searchField, InputMethodManager.SHOW_IMPLICIT)
    }
  }

  private fun closeSearch() {
    hideKeyboard()
    searchRow.visibility = View.GONE
    val wasFiltering = searchQuery.isNotBlank()
    searchQuery = ""
    searchField.setText("")
    if (wasFiltering) renderGames()
  }

  private fun hideKeyboard() {
    getSystemService(InputMethodManager::class.java)
      ?.hideSoftInputFromWindow(searchField.windowToken, 0)
    searchField.clearFocus()
  }

  private fun focusFirstGame() {
    val first: View? = when (viewMode) {
      LibraryViewMode.LIST -> gamesListContainer.getChildAt(0)
      LibraryViewMode.GRID -> (gamesGridContainer.getChildAt(0) as? ViewGroup)?.getChildAt(0)
      LibraryViewMode.CAROUSEL -> carouselSnapHelper.findSnapView(carouselLayoutManager)
    }
    first?.requestFocus()
  }

  /*
   * Every word typed must appear in the game's name, its executable's name or
   * its file name; case, spaces and punctuation don't count, so "spongebob",
   * "Sponge Bob" and "sponge-bob" all find it.
   */
  private fun filterGames(games: List<GameEntry>, query: String): List<GameEntry> {
    val words = query.trim().split(Regex("\\s+"))
      .map { collapseCoverKey(it) }
      .filter { it.isNotEmpty() }
    if (words.isEmpty()) return games
    return games.filter { game ->
      val haystack = collapseCoverKey(
        game.title + " " + (game.xbeTitle ?: "") + " " + game.relativePath.substringAfterLast('/')
      )
      words.all { haystack.contains(it) }
    }
  }

  /*
   * A controller's Start opens search on the library (Start again, or B,
   * closes it); the keyboard's search key too.
   */
  override fun dispatchKeyEvent(event: KeyEvent): Boolean {
    val code = event.keyCode
    if ((code == KeyEvent.KEYCODE_BUTTON_START || code == KeyEvent.KEYCODE_SEARCH) &&
      ::searchRow.isInitialized
    ) {
      if (event.action == KeyEvent.ACTION_UP && !event.isCanceled) toggleSearch()
      return true
    }
    return super.dispatchKeyEvent(event)
  }

  // ---------------------------------------------------------------- layout

  /* The compact bar's buttons do what the full header's do. */
  private fun setupCompactHeader() {
    fun mirror(compactId: Int, action: (View) -> Unit) {
      findViewById<View>(compactId).setOnClickListener(action)
    }
    mirror(R.id.btn_compact_dashboard) { btnBootDashboard.performClick() }
    mirror(R.id.btn_compact_snapshots) { btnSnapshots.performClick() }
    mirror(R.id.btn_compact_search) { toggleSearch() }
    mirror(R.id.btn_compact_refresh) { showRefreshMenu(it) }
    mirror(R.id.btn_compact_saves) { findViewById<View>(R.id.btn_library_saves).performClick() }
    mirror(R.id.btn_compact_settings) { btnSettings.performClick() }
    mirror(R.id.btn_compact_about) { showAboutDialog() }
    mirror(R.id.btn_compact_view) {
      setDisplayMode(
        when (viewMode) {
          LibraryViewMode.LIST -> LibraryViewMode.GRID
          LibraryViewMode.GRID -> LibraryViewMode.CAROUSEL
          LibraryViewMode.CAROUSEL -> LibraryViewMode.LIST
        }
      )
    }
  }

  /*
   * Compact (LibraryUi.isCompact) swaps the three header rows for one bar and
   * trims the card's padding, so a carousel cover fits a short screen (#88).
   */
  private fun applyLibraryLayout() {
    compactLayout = LibraryUi.isCompact(this)
    showCoverTitles = LibraryUi.showTitles(this)
    val full = if (compactLayout) View.GONE else View.VISIBLE
    findViewById<View>(R.id.library_header_compact).visibility =
      if (compactLayout) View.VISIBLE else View.GONE
    findViewById<View>(R.id.library_header_title_row).visibility = full
    findViewById<View>(R.id.library_header_actions_row).visibility = full
    findViewById<View>(R.id.library_header_hint_row).visibility = full
    /* No room for the name beside eight buttons on a narrow screen. */
    findViewById<View>(R.id.library_compact_title).visibility =
      if (resources.configuration.screenWidthDp >= 520) View.VISIBLE else View.GONE

    val pad = dp(if (compactLayout) 12 else 24)
    val content = findViewById<View>(R.id.library_card_content)
    content.setPadding(pad, pad, pad, pad)
    (gamesCarousel.layoutParams as? ViewGroup.MarginLayoutParams)?.let { lp ->
      lp.marginStart = -pad
      lp.marginEnd = -pad
      gamesCarousel.layoutParams = lp
    }
    (findViewById<View>(R.id.library_loading_row).layoutParams as? ViewGroup.MarginLayoutParams)?.let { lp ->
      lp.topMargin = dp(if (compactLayout) 4 else 20)
      findViewById<View>(R.id.library_loading_row).layoutParams = lp
    }
    syncCompactViewButton()
  }

  private fun syncCompactViewButton() {
    findViewById<ImageButton>(R.id.btn_compact_view)?.setImageResource(
      when (viewMode) {
        LibraryViewMode.LIST -> R.drawable.ic_xemu_view_list
        LibraryViewMode.GRID -> R.drawable.ic_xemu_grid_view
        LibraryViewMode.CAROUSEL -> R.drawable.ic_xemu_view_carousel
      }
    )
  }

  // ---------------------------------------------------------------- covers

  private fun showRefreshMenu(anchor: View) {
    PopupMenu(this, anchor).apply {
      menu.add(0, 1, 0, R.string.library_refresh)
      menu.add(0, 2, 1, R.string.library_covers_redownload)
      setOnMenuItemClickListener { item ->
        when (item.itemId) {
          1 -> refreshLibrary()
          2 -> confirmRedownloadCovers()
        }
        true
      }
    }.show()
  }

  private fun fetchedCoverListFile(): File = File(filesDir, "X1_Covers.txt")

  private fun confirmRedownloadCovers() {
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.library_covers_redownload_title)
      .setMessage(R.string.library_covers_redownload_message)
      .setPositiveButton(R.string.library_covers_redownload_action) { _, _ -> redownloadCovers() }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  /*
   * Covers missing or wrong (#87): the list of covers is fetched again from
   * the covers repository, which gains covers after the app ships, then every
   * downloaded cover is dropped so each game is matched and fetched afresh.
   */
  private fun redownloadCovers() {
    Toast.makeText(this, R.string.library_covers_redownload_started, Toast.LENGTH_SHORT).show()
    Thread {
      val listed = fetchCoverList()
      runOnUiThread {
        if (isFinishing || isDestroyed) return@runOnUiThread
        if (!listed) {
          Toast.makeText(this, R.string.library_covers_list_failed, Toast.LENGTH_LONG).show()
        }
        persistedCoversDir().deleteRecursively()
        imageLoader.memoryCache?.clear()
        imageLoader.diskCache?.clear()
        synchronized(coverIndexLock) {
          coverIndexLoaded = false
          coverIndex.clear()
          coverCollapsedIndex.clear()
          coverMainTitleIndex.clear()
          coverEntries.clear()
          chihiroCoverIndex.clear()
        }
        boxArtCache.clear()
        boxArtMisses.clear()
        renderGames()
      }
    }.start()
  }

  /* The repository's cover file names into fetchedCoverListFile; false when that failed. */
  private fun fetchCoverList(): Boolean {
    var connection: HttpURLConnection? = null
    return try {
      connection = URL(COVER_TREE_URL).openConnection() as HttpURLConnection
      connection.connectTimeout = 8000
      connection.readTimeout = 15000
      connection.setRequestProperty("Accept", "application/vnd.github+json")
      if (connection.responseCode != HttpURLConnection.HTTP_OK) return false
      val body = connection.inputStream.bufferedReader().use { it.readText() }
      val tree = JSONObject(body).getJSONArray("tree")
      val names = ArrayList<String>(tree.length())
      for (i in 0 until tree.length()) {
        val entry = tree.getJSONObject(i)
        val path = entry.optString("path")
        if (entry.optString("type") == "blob" && !path.contains('/') &&
          path.endsWith(".png", ignoreCase = true)
        ) {
          names.add(path)
        }
      }
      if (names.size < 100) return false
      val target = fetchedCoverListFile()
      val temp = File(filesDir, "X1_Covers.txt.tmp")
      temp.writeText(names.joinToString("\n", postfix = "\n"))
      temp.renameTo(target)
    } catch (_: Exception) {
      false
    } finally {
      connection?.disconnect()
    }
  }

  /*
   * One entry for a game's cover: a cover from the covers repository by
   * name, an image from the device, or back to the automatic one.
   */
  private fun showCoverOptions(game: GameEntry) {
    val hasCustomCover = getCustomCoverFile(game).exists()
    val labels = buildList {
      add(getString(R.string.library_choose_box_art))
      add(getString(R.string.library_custom_cover_set_option))
      if (hasCustomCover) add(getString(R.string.library_custom_cover_remove_option))
    }
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.library_change_cover)
      .setItems(labels.toTypedArray()) { _, which ->
        when (which) {
          0 -> showBoxArtPicker(game)
          1 -> {
            pendingCustomCoverGame = game
            pickCustomCover.launch("image/*")
          }
          2 -> removeCustomCover(game)
        }
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  /* Picks one of the repository's covers for [game] by name, saved as its custom cover. */
  private fun showBoxArtPicker(game: GameEntry) {
    Thread {
      ensureCoverIndexLoaded()
      val names = synchronized(coverIndexLock) { coverFileNames.toList() }
        .distinct()
        .sortedBy { it.lowercase(Locale.ROOT) }
      runOnUiThread {
        if (isFinishing || isDestroyed || names.isEmpty()) return@runOnUiThread
        showBoxArtPickerDialog(game, names)
      }
    }.start()
  }

  private fun showBoxArtPickerDialog(game: GameEntry, names: List<String>) {
    val shown = ArrayList<String>()
    val labels = ArrayList<String>()
    val field = EditText(this).apply {
      hint = getString(R.string.library_choose_box_art_hint)
      maxLines = 1
      inputType = android.text.InputType.TYPE_CLASS_TEXT
      imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI
    }
    val list = ListView(this)
    val adapter = android.widget.ArrayAdapter<String>(this, android.R.layout.simple_list_item_1, labels)
    list.adapter = adapter
    fun filter(query: String) {
      val words = query.trim().split(Regex("\\s+")).map { collapseCoverKey(it) }.filter { it.isNotEmpty() }
      shown.clear()
      names.filterTo(shown) { name ->
        val key = collapseCoverKey(name.removeSuffix(".png"))
        words.all { key.contains(it) }
      }
      labels.clear()
      shown.mapTo(labels) { it.removeSuffix(".png") }
      adapter.notifyDataSetChanged()
    }
    /* Start on the words of the game's own name that a cover could share. */
    val seed = normalizeLookupTitle(game.title).split(' ')
      .firstOrNull { collapseCoverKey(it).length >= 4 && collapseCoverKey(it) !in setOf("nickelodeon", "disney", "disneys") }
      .orEmpty()
    field.setText(seed)
    filter(seed)
    field.addTextChangedListener(object : TextWatcher {
      override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
      override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
      override fun afterTextChanged(s: Editable?) = filter(s?.toString().orEmpty())
    })
    val box = LinearLayout(this).apply {
      orientation = LinearLayout.VERTICAL
      setPadding(dp(20), dp(8), dp(20), 0)
      addView(field, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
      addView(list, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(320)))
    }
    lateinit var dialog: androidx.appcompat.app.AlertDialog
    list.setOnItemClickListener { _, _, position, _ ->
      val name = shown.getOrNull(position) ?: return@setOnItemClickListener
      dialog.dismiss()
      saveRepositoryCover(game, name)
    }
    dialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.library_choose_box_art)
      .setView(box)
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun saveRepositoryCover(game: GameEntry, fileName: String) {
    val url = coverRepoBaseUrl + URLEncoder.encode(fileName, "UTF-8").replace("+", "%20")
    Thread {
      val ok = try {
        val dir = customCoversDir()
        if (!dir.exists()) dir.mkdirs()
        val target = getCustomCoverFile(game)
        val temp = File(dir, target.name + ".tmp")
        val connection = URL(url).openConnection() as HttpURLConnection
        connection.connectTimeout = 8000
        connection.readTimeout = 15000
        try {
          if (connection.responseCode != HttpURLConnection.HTTP_OK) throw IOException("HTTP " + connection.responseCode)
          connection.inputStream.use { input -> FileOutputStream(temp).use { input.copyTo(it) } }
        } finally {
          connection.disconnect()
        }
        temp.length() > 0L && temp.renameTo(target)
      } catch (_: Exception) {
        false
      }
      runOnUiThread {
        if (isFinishing || isDestroyed) return@runOnUiThread
        if (ok) {
          boxArtCache.remove(normalizeCoverKey(game.title))
          renderGames()
          Toast.makeText(this, R.string.library_custom_cover_set, Toast.LENGTH_SHORT).show()
        } else {
          Toast.makeText(this, R.string.library_choose_box_art_failed, Toast.LENGTH_SHORT).show()
        }
      }
    }.start()
  }

  /** The games folder read again: games added or removed, a folder changed in Settings. */
  private fun refreshLibrary() {
    gamesFolderUri = prefs.getString("gamesFolderUri", null)?.let(Uri::parse)
    boxArtMisses.clear()
    loadGames()
  }

  override fun onDestroy() {
    super.onDestroy()
    coverPersistenceExecutor.shutdownNow()
  }

  /*
   * Back (including a controller's B button) on the library used to close the
   * app instantly. Ask first when the library is the root of the task; from
   * anywhere else Back keeps its normal meaning.
   */
  private fun registerExitConfirmation() {
    onBackPressedDispatcher.addCallback(
      this,
      object : OnBackPressedCallback(true) {
        override fun handleOnBackPressed() {
          if (::searchRow.isInitialized && searchRow.visibility == View.VISIBLE) {
            closeSearch()
            return
          }
          if (!isTaskRoot) {
            isEnabled = false
            onBackPressedDispatcher.onBackPressed()
            isEnabled = true
            return
          }
          if (exitDialog?.isShowing == true) {
            return
          }
          exitDialog = MaterialAlertDialogBuilder(
            this@GameLibraryActivity,
            R.style.ThemeOverlay_Xemu_RoundedDialog
          )
            .setTitle(getString(R.string.library_exit_title, getString(R.string.app_name)))
            .setMessage(R.string.library_exit_message)
            .setPositiveButton(R.string.library_exit_confirm) { _, _ -> finish() }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
        }
      }
    )
  }

  private fun tryRestartLastGameFromIntent(): Boolean {
    if (!intent.getBooleanExtra(EXTRA_RESTART_LAST_GAME, false)) {
      return false
    }

    val dvdUri = prefs.getString("dvdUri", null)?.let(Uri::parse)
    val dvdPath = prefs.getString("dvdPath", null)
    val hasDvd = when {
      dvdUri != null -> hasPersistedReadPermission(dvdUri)
      dvdPath != null -> File(dvdPath).isFile
      else -> false
    }
    if (!hasDvd) {
      Toast.makeText(this, getString(R.string.library_restart_failed), Toast.LENGTH_SHORT).show()
      return false
    }

    prefs.edit()
      .putBoolean("skip_game_picker", false)
      .apply()

    launchMainActivityForRestart()
    return true
  }

  /**
   * "Try in xemu" from a hakuX error (HakuxCoreActivity.showFatal): the same disc in
   * xemu, with the overrides of the launch that failed, which are still in prefs. The
   * game's own core setting changes only when the user ticked "always".
   */
  private fun tryRetryInXemuFromIntent(): Boolean {
    val disc = intent.getStringExtra(EXTRA_RETRY_IN_XEMU)?.let(Uri::parse) ?: return false
    val gamePath = intent.getStringExtra(EXTRA_RETRY_GAME_PATH)

    if (gamePath != null) {
      val overrides = PerGameSettingsManager.loadOverrides(this, gamePath) +
        (HakuxLaunch.PREF_CORE to HakuxLaunch.CORE_XEMU)
      PerGameSettingsManager.saveOverrides(this, gamePath, overrides)
    }
    if (!HakuxLaunch.xemuFilesReady(this)) {
      Toast.makeText(this, R.string.xemu_files_required, Toast.LENGTH_LONG).show()
      startActivity(
        Intent(this, SetupWizardActivity::class.java)
          .putExtra(SetupWizardActivity.EXTRA_REQUIRE_XEMU_FILES, true)
      )
      return false
    }

    val editor = prefs.edit()
      .putString(PerGameSettingsManager.runtimeKey(HakuxLaunch.PREF_CORE), HakuxLaunch.CORE_XEMU)
      .putBoolean("skip_game_picker", false)
    if (disc.scheme == "file") {
      editor.putString("dvdPath", disc.path).remove("dvdUri")
    } else {
      editor.putString("dvdUri", disc.toString()).remove("dvdPath")
    }
    editor.commit()
    launchXemu()
    return true
  }

  private fun launchMainActivityForRestart() {
    EmulationProcessHandoff.launch(this, Intent(this, MainActivity::class.java))
  }

  private fun launchDashboard() {
    // The hakuX core boots the dashboard imported into its own hard disk (Settings).
    if (HakuxLaunch.globalCore(prefs) == HakuxLaunch.CORE_HAKUX) {
      if (HakuxLaunch.hakuxDashboard(this).isFile) {
        HakuxLaunch.launchDashboard(this)
      } else {
        Toast.makeText(this, getString(R.string.library_hakux_dashboard_missing), Toast.LENGTH_LONG).show()
      }
      return
    }
    if (!hasAccessibleCoreFiles()) {
      Toast.makeText(this, getString(R.string.library_boot_dashboard_failed), Toast.LENGTH_LONG).show()
      return
    }

    // Custom dashboards can boot from an xboxdash.xbe alias even when the HDD
    // does not look like a stock retail dashboard, so don't gate launch here.
    // MainActivity runs in :xemu, so the disc selection must be flushed before
    // the other process reads SharedPreferences during startup.
    val launchEditor = prefs.edit()
    PerGameSettingsManager.applyRuntimeOverridesToEditor(
      context = this,
      editor = launchEditor,
      relativePath = null,
    )
    launchEditor
      .remove("dvdUri")
      .remove("dvdPath")
      .putBoolean("skip_game_picker", false)
      .commit()

    EmulationProcessHandoff.launch(this, Intent(this, MainActivity::class.java))
  }

  private fun hasAccessibleCoreFiles(): Boolean {
    return isConfiguredFileAccessible("mcpxPath", "mcpxUri") &&
      isConfiguredFileAccessible("flashPath", "flashUri") &&
      isConfiguredFileAccessible("hddPath", "hddUri")
  }

  private fun isConfiguredFileAccessible(pathKey: String, uriKey: String): Boolean {
    val localPath = prefs.getString(pathKey, null)
    if (!localPath.isNullOrBlank() && File(localPath).isFile) {
      return true
    }

    val uri = prefs.getString(uriKey, null)?.let(Uri::parse)
    return uri != null && hasPersistedReadPermission(uri)
  }

  private fun resolveConfiguredLocalHddFile(): File? {
    val path = prefs.getString("hddPath", null) ?: return null
    val file = File(path)
    return file.takeIf { it.isFile }
  }

  private fun slotName(slot: Int) = "android_slot_$slot"

  private fun snapshotPreviewDir(): File = File(filesDir, "x1box/snapshots")

  private fun snapshotPreviewDirs(): List<File> {
    val dirs = ArrayList<File>(2)
    dirs.add(snapshotPreviewDir())
    getExternalFilesDir(null)?.let { dirs.add(File(it, "x1box/snapshots")) }
    return dirs.distinctBy { it.absolutePath }
  }

  private fun slotNameAliases(slot: Int): List<String> {
    val aliases = linkedSetOf(
      slotName(slot),
      "slot_$slot",
      "slot$slot",
      "snapshot_$slot",
    )
    return aliases.toList()
  }

  private fun resolveSnapshotPreviewFile(slot: Int, extension: String): File? {
    for (dir in snapshotPreviewDirs()) {
      for (name in slotNameAliases(slot)) {
        val file = File(dir, "$name.$extension")
        if (file.isFile) {
          return file
        }
      }
    }
    return null
  }

  private fun extractDisplayName(rawName: String?): String? {
    if (rawName.isNullOrBlank()) {
      return null
    }
    val decoded = Uri.decode(rawName)
    val leaf = decoded.substringAfterLast('/').substringAfterLast(':')
    if (leaf.isBlank()) {
      return null
    }
    val stem = leaf.substringBeforeLast('.', leaf).trim()
    return stem.takeIf { it.isNotEmpty() }
  }

  private fun fallbackCurrentGameName(): String {
    val pathName = extractDisplayName(prefs.getString("dvdPath", null)?.let { File(it).name })
    if (!pathName.isNullOrEmpty()) {
      return pathName
    }
    val uriName = extractDisplayName(prefs.getString("dvdUri", null))
    if (!uriName.isNullOrEmpty()) {
      return uriName
    }
    return getString(R.string.snapshot_unknown_game)
  }

  private fun readSnapshotGameTitle(slot: Int): String {
    val title = runCatching {
      val file = resolveSnapshotPreviewFile(slot, "title")
      if (file != null && file.exists()) {
        file.readText(Charsets.UTF_8).trim()
      } else {
        ""
      }
    }.getOrDefault("")

    if (title.isNotEmpty()) {
      return title
    }

    return if (resolveSnapshotPreviewFile(slot, "thm") != null) {
      fallbackCurrentGameName()
    } else {
      getString(R.string.snapshot_empty_slot)
    }
  }

  private fun decodeSnapshotThumbnail(slot: Int): Bitmap? {
    val sourceFile = resolveSnapshotPreviewFile(slot, "thm") ?: return null
    val bytes = runCatching { sourceFile.readBytes() }.getOrNull() ?: return null
    if (bytes.size < SNAPSHOT_PREVIEW_HEADER_SIZE) {
      return null
    }

    if (bytes[0] != 'X'.code.toByte() ||
      bytes[1] != '1'.code.toByte() ||
      bytes[2] != 'T'.code.toByte() ||
      bytes[3] != 'H'.code.toByte()) {
      return null
    }

    val header = ByteBuffer.wrap(bytes, 4, 8).order(ByteOrder.LITTLE_ENDIAN)
    val version = header.short.toInt() and 0xFFFF
    val width = header.short.toInt() and 0xFFFF
    val height = header.short.toInt() and 0xFFFF
    val channels = header.short.toInt() and 0xFFFF

    if (version != 1 || channels != 4 || width <= 0 || height <= 0) {
      return null
    }

    val pixelBytesLong = width.toLong() * height.toLong() * channels.toLong()
    if (pixelBytesLong <= 0 || pixelBytesLong > Int.MAX_VALUE) {
      return null
    }

    val pixelBytes = pixelBytesLong.toInt()
    if (bytes.size < SNAPSHOT_PREVIEW_HEADER_SIZE + pixelBytes) {
      return null
    }

    val pixels = IntArray(width * height)
    var src = SNAPSHOT_PREVIEW_HEADER_SIZE
    for (y in 0 until height) {
      val dstRow = (height - 1 - y) * width
      for (x in 0 until width) {
        val r = bytes[src].toInt() and 0xFF
        val g = bytes[src + 1].toInt() and 0xFF
        val b = bytes[src + 2].toInt() and 0xFF
        pixels[dstRow + x] = (0xFF shl 24) or (r shl 16) or (g shl 8) or b
        src += 4
      }
    }

    return Bitmap.createBitmap(pixels, width, height, Bitmap.Config.ARGB_8888)
  }

  private fun loadSnapshotSlotPreviews(): List<SnapshotSlotPreview> {
    return (1..TOTAL_SNAPSHOT_SLOTS).map { slot ->
      SnapshotSlotPreview(
        slot = slot,
        slotLabel = getString(R.string.snapshot_slot_label, slot),
        gameTitle = readSnapshotGameTitle(slot),
        thumbnail = decodeSnapshotThumbnail(slot),
      )
    }
  }

  private fun showSnapshotPreviewDialog(preview: SnapshotSlotPreview) {
    val bitmap = preview.thumbnail ?: return
    val image = ImageView(this).apply {
      setImageBitmap(bitmap)
      adjustViewBounds = true
      scaleType = ImageView.ScaleType.FIT_CENTER
      setPadding(16, 16, 16, 16)
    }

    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(getString(R.string.snapshot_preview_title, preview.slot, preview.gameTitle))
      .setView(image)
      .setPositiveButton(android.R.string.ok, null)
      .show()
  }

  private fun launchMainActivityWithSnapshot(slot: Int) {
    val intent = Intent(this, MainActivity::class.java).apply {
      putExtra(MainActivity.EXTRA_AUTO_LOAD_SNAPSHOT_SLOT, slot)
    }
    EmulationProcessHandoff.launch(this, intent)
  }

  private fun showSnapshotStartupPicker() {
    // Snapshots belong to the core that made them: xemu's are the whole console,
    // hakuX's its own kernel and GPU, and neither can load the other's. The dialog
    // shows one core's at a time, the selected core's first.
    var hakux = HakuxLaunch.globalCore(prefs) == HakuxLaunch.CORE_HAKUX
    val pad = (16 * resources.displayMetrics.density).toInt()
    val content = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
    val header = LinearLayout(this).apply {
      orientation = LinearLayout.HORIZONTAL
      gravity = android.view.Gravity.CENTER_VERTICAL
      setPadding(pad + pad / 2, pad + pad / 2, pad, 0)
    }
    header.addView(TextView(this).apply {
      setText(R.string.snapshot_select_load_slot)
      setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_HeadlineSmall)
      layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
    })
    val toggle = com.google.android.material.button.MaterialButtonToggleGroup(this).apply {
      isSingleSelection = true
      isSelectionRequired = true
    }
    val xemuButton = MaterialButton(this, null, com.google.android.material.R.attr.materialButtonOutlinedStyle).apply {
      id = View.generateViewId()
      setText(R.string.settings_core_xemu_short)
    }
    val hakuxButton = MaterialButton(this, null, com.google.android.material.R.attr.materialButtonOutlinedStyle).apply {
      id = View.generateViewId()
      setText(R.string.settings_core_hakux_short)
    }
    toggle.addView(xemuButton)
    toggle.addView(hakuxButton)
    header.addView(toggle)
    content.addView(header)
    content.addView(TextView(this).apply {
      setText(R.string.snapshot_cores_note)
      setTextAppearance(com.google.android.material.R.style.TextAppearance_Material3_BodySmall)
      setPadding(pad + pad / 2, pad / 2, pad + pad / 2, pad / 2)
    })
    val listView = ListView(this)
    content.addView(listView, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f))
    val emptyText = TextView(this).apply {
      setText(R.string.snapshot_hakux_none)
      setPadding(pad + pad / 2, pad, pad + pad / 2, pad)
      visibility = View.GONE
    }
    content.addView(emptyText)
    lateinit var dialog: androidx.appcompat.app.AlertDialog

    fun showXemu() {
      val previews = loadSnapshotSlotPreviews()
      emptyText.visibility = View.GONE
      listView.adapter = object : BaseAdapter() {
        override fun getCount(): Int = previews.size
        override fun getItem(position: Int): SnapshotSlotPreview = previews[position]
        override fun getItemId(position: Int): Long = previews[position].slot.toLong()

        override fun getView(position: Int, convertView: View?, parent: ViewGroup): View {
          val view = convertView ?: layoutInflater.inflate(R.layout.item_snapshot_slot, parent, false)
          val preview = getItem(position)

          val slotLabel = view.findViewById<TextView>(R.id.snapshot_slot_label)
          val gameTitle = view.findViewById<TextView>(R.id.snapshot_game_title)
          val previewHint = view.findViewById<TextView>(R.id.snapshot_preview_hint)
          val thumbnail = view.findViewById<ImageView>(R.id.snapshot_thumbnail)

          slotLabel.text = preview.slotLabel
          gameTitle.text = preview.gameTitle

          if (preview.thumbnail != null) {
            thumbnail.setImageBitmap(preview.thumbnail)
            previewHint.text = getString(R.string.snapshot_preview_tap_hint)
            previewHint.visibility = View.VISIBLE
            thumbnail.setOnClickListener {
              showSnapshotPreviewDialog(preview)
            }
          } else {
            thumbnail.setImageResource(R.drawable.ic_xemu_image_placeholder)
            previewHint.text = getString(R.string.snapshot_preview_unavailable)
            previewHint.visibility = View.VISIBLE
            thumbnail.setOnClickListener(null)
          }

          return view
        }
      }
      listView.setOnItemClickListener { _, _, position, _ ->
        val slot = previews[position].slot
        dialog.dismiss()
        launchMainActivityWithSnapshot(slot)
      }
    }

    fun showHakux() {
      val states = com.izzy2lost.x1box.hakux.HakuxStateStore.all(this)
      val format = java.text.DateFormat.getDateTimeInstance(java.text.DateFormat.MEDIUM, java.text.DateFormat.SHORT)
      emptyText.visibility = if (states.isEmpty()) View.VISIBLE else View.GONE
      listView.adapter = object : BaseAdapter() {
        override fun getCount(): Int = states.size
        override fun getItem(position: Int) = states[position]
        override fun getItemId(position: Int): Long = position.toLong()

        override fun getView(position: Int, convertView: View?, parent: ViewGroup): View {
          val view = convertView ?: layoutInflater.inflate(R.layout.item_snapshot_slot, parent, false)
          val state = getItem(position)
          view.findViewById<TextView>(R.id.snapshot_slot_label).text = getString(R.string.snapshot_slot_label, state.slot)
          view.findViewById<TextView>(R.id.snapshot_game_title).text = state.gameName
          view.findViewById<TextView>(R.id.snapshot_preview_hint).apply {
            text = format.format(java.util.Date(state.state.lastModified()))
            visibility = View.VISIBLE
          }
          val thumbnail = view.findViewById<ImageView>(R.id.snapshot_thumbnail)
          val bitmap = state.thumb.takeIf { it.isFile }?.let {
            android.graphics.BitmapFactory.decodeFile(it.path, android.graphics.BitmapFactory.Options().apply { inSampleSize = 4 })
          }
          if (bitmap != null) thumbnail.setImageBitmap(bitmap) else thumbnail.setImageResource(R.drawable.ic_xemu_image_placeholder)
          thumbnail.setOnClickListener(null)
          return view
        }
      }
      listView.setOnItemClickListener { _, _, position, _ ->
        val state = states[position]
        dialog.dismiss()
        launchHakuxWithState(state.dvdUri, state.state.absolutePath)
      }
    }

    toggle.check(if (hakux) hakuxButton.id else xemuButton.id)
    if (hakux) showHakux() else showXemu()
    toggle.addOnButtonCheckedListener { _, checkedId, isChecked ->
      if (!isChecked) return@addOnButtonCheckedListener
      hakux = checkedId == hakuxButton.id
      if (hakux) showHakux() else showXemu()
    }

    dialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setView(content)
      .setNegativeButton(android.R.string.cancel, null)
      .create()

    dialog.show()
  }

  /** A hakuX savestate: the image's saves to the core's disk first, as any hakuX launch. */
  private fun launchHakuxWithState(dvdUri: String, statePath: String) {
    HakuxHddSync.async({ HakuxHddSync.exportBeforeRun(this) }) { ok ->
      runOnUiThread {
        if (!ok) {
          Toast.makeText(this, R.string.hakux_sync_failed, Toast.LENGTH_LONG).show()
        }
        // an unpacked Chihiro game's states are kept by its folder (HakuxCoreActivity.chihiroDir)
        if (dvdUri.startsWith(HakuxLaunch.CHIHIRO_STATE_KEY)) {
          val dir = File(dvdUri.removePrefix(HakuxLaunch.CHIHIRO_STATE_KEY))
          if (!HakuxLaunch.launchChihiro(this, dir, statePath)) {
            Toast.makeText(this, R.string.hakux_state_load_failed, Toast.LENGTH_SHORT).show()
          }
        } else {
          HakuxLaunch.launch(this, dvdUri, statePath)
        }
      }
    }
  }

  private fun loadGames() {
    val folderUri = gamesFolderUri
    if (!isFolderReady(folderUri)) {
      setLoading(false)
      currentGames = emptyList()
      renderGames()
      return
    }
    val readyFolderUri = folderUri ?: return

    setLoading(true, getString(R.string.library_loading_games))

    val generation = ++scanGeneration
    Thread {
      loadDiscFormatCacheIfNeeded()
      val games = scanFolderForGames(readyFolderUri)
      // which disc each title is, so its hakuX states can come down from the cloud
      com.izzy2lost.x1box.cloud.CloudStates.rememberGames(this, games.map { it.titleId to it.uri.toString() })
      runOnUiThread {
        if (generation != scanGeneration) {
          return@runOnUiThread
        }
        setLoading(false)
        currentGames = games
        renderGames()
      }
    }.start()
  }

  private fun syncDisplayModeUi() {
    btnViewList.isChecked = viewMode == LibraryViewMode.LIST
    btnViewGrid.isChecked = viewMode == LibraryViewMode.GRID
    btnViewCarousel.isChecked = viewMode == LibraryViewMode.CAROUSEL
    gamesListContainer.visibility =
      if (viewMode == LibraryViewMode.LIST) View.VISIBLE else View.GONE
    gamesGridContainer.visibility =
      if (viewMode == LibraryViewMode.GRID) View.VISIBLE else View.GONE
    gamesCarousel.visibility =
      if (viewMode == LibraryViewMode.CAROUSEL) View.VISIBLE else View.GONE
  }

  private fun setDisplayMode(nextMode: LibraryViewMode) {
    if (nextMode == viewMode) {
      syncDisplayModeUi()
      return
    }
    viewMode = nextMode
    prefs.edit()
      .putString("library_view_mode", viewMode.name)
      .putBoolean("library_cover_grid", viewMode == LibraryViewMode.GRID)
      .apply()
    syncDisplayModeUi()
    syncCompactViewButton()
    renderGames()
  }

  private fun setLoading(loading: Boolean, message: String? = null) {
    if (message != null) {
      loadingText.text = message
    }
    loadingSpinner.visibility = if (loading) View.VISIBLE else View.GONE
    loadingText.visibility = if (loading) View.VISIBLE else View.GONE
    if (!loading) {
      findViewById<SwipeRefreshLayout>(R.id.library_refresh).isRefreshing = false
    }
  }

  private fun renderGames() {
    searchHandler.removeCallbacks(applySearch)
    val games = filterGames(currentGames, searchQuery)
    syncDisplayModeUi()
    updateConvertButtonState(currentGames)
    gamesListContainer.removeAllViews()
    gamesGridContainer.removeAllViews()
    if (viewMode != LibraryViewMode.CAROUSEL || games.isEmpty()) {
      carouselAdapter = null
      gamesCarousel.adapter = null
    }
    val searching = searchQuery.isNotBlank()
    searchCount.text = if (searching) {
      getString(R.string.library_search_count, games.size, currentGames.size)
    } else {
      ""
    }
    emptyText.text = if (searching && currentGames.isNotEmpty()) {
      getString(R.string.library_search_no_match, searchQuery.trim())
    } else {
      getString(R.string.library_empty_games)
    }
    emptyText.visibility = if (games.isEmpty()) View.VISIBLE else View.GONE
    if (games.isEmpty()) {
      return
    }

    when (viewMode) {
      LibraryViewMode.LIST -> renderList(games)
      LibraryViewMode.GRID -> renderCoverGrid(games)
      LibraryViewMode.CAROUSEL -> renderCarousel(games)
    }
  }

  private fun updateConvertButtonState(games: List<GameEntry> = currentGames) {
    val hasConvertible = XisoConverterNative.isAvailable() &&
      !isConvertingIso &&
      games.any { game -> isConvertibleIso(game) }
    btnConvertIso.visibility = if (hasConvertible) View.VISIBLE else View.GONE
  }

  private fun renderList(games: List<GameEntry>) {
    val inflater = LayoutInflater.from(this)
    for (game in games) {
      val item = inflater.inflate(R.layout.item_game_entry, gamesListContainer, false)
      val nameText = item.findViewById<TextView>(R.id.game_name_text)
      val convertWarningText = item.findViewById<TextView>(R.id.game_convert_warning_text)
      val sizeText = item.findViewById<TextView>(R.id.game_size_text)
      val pathText = item.findViewById<TextView>(R.id.game_path_text)
      val coverImage = item.findViewById<ImageView>(R.id.game_list_cover_image)

      nameText.text = game.title
      bindConvertibleWarning(convertWarningText, game)
      sizeText.text = buildGameSizeText(game)
      pathText.text = game.relativePath

      item.setOnClickListener { launchGame(game) }
      item.setOnLongClickListener { showGameContextMenu(game); true }
      item.setOnFocusChangeListener { view, hasFocus -> if (hasFocus) scrollIntoView(view) }
      LibraryUi.applyTheme(item)
      bindCoverArt(coverImage, game)
      gamesListContainer.addView(item)
    }
  }

  private fun renderCoverGrid(games: List<GameEntry>) {
    val inflater = LayoutInflater.from(this)
    var row: LinearLayout? = null
    val columns = resolveCoverGridColumns()
    val spacingPx = dp(8)
    val halfSpacingPx = spacingPx / 2

    for ((index, game) in games.withIndex()) {
      val columnIndex = index % columns
      if (columnIndex == 0) {
        row = LinearLayout(this).apply {
          orientation = LinearLayout.HORIZONTAL
          /* Let the focused cell scale up without being clipped by its row. */
          clipChildren = false
          clipToPadding = false
        }
        val rowLp = LinearLayout.LayoutParams(
          LinearLayout.LayoutParams.MATCH_PARENT,
          LinearLayout.LayoutParams.WRAP_CONTENT
        )
        if (index >= columns) {
          rowLp.topMargin = dp(12)
        }
        gamesGridContainer.addView(row, rowLp)
      }

      val item = inflater.inflate(R.layout.item_game_cover, row, false)
      val itemLp = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
      itemLp.marginStart = if (columnIndex == 0) 0 else halfSpacingPx
      itemLp.marginEnd = if (columnIndex == columns - 1) 0 else halfSpacingPx
      row!!.addView(item, itemLp)

      val nameText = item.findViewById<TextView>(R.id.game_cover_name_text)
      val convertWarningText = item.findViewById<TextView>(R.id.game_cover_convert_warning_text)
      val coverImage = item.findViewById<ImageView>(R.id.game_cover_image)

      nameText.text = game.title
      nameText.visibility = if (showCoverTitles) View.VISIBLE else View.GONE
      bindConvertibleWarning(convertWarningText, game)
      item.setOnClickListener { launchGame(game) }
      item.setOnLongClickListener { showGameContextMenu(game); true }
      /*
       * The green frame in the item's foreground already marks focus; lifting
       * and enlarging the focused cover makes it readable at a glance when
       * navigating with a controller, which is the only way to move focus
       * here.
       */
      item.setOnFocusChangeListener { view, hasFocus ->
        val scale = if (hasFocus) COVER_FOCUS_SCALE else 1f
        view.animate()
          .scaleX(scale)
          .scaleY(scale)
          .setDuration(COVER_FOCUS_ANIM_MS)
          .start()
        view.z = if (hasFocus) dp(8).toFloat() else 0f
        if (hasFocus) scrollIntoView(view)
      }
      bindCoverArt(coverImage, game)
    }

    val remainder = games.size % columns
    if (remainder != 0) {
      for (columnIndex in remainder until columns) {
        val filler = Space(this)
        val fillerLp = LinearLayout.LayoutParams(0, 0, 1f)
        fillerLp.marginStart = if (columnIndex == 0) 0 else halfSpacingPx
        fillerLp.marginEnd = if (columnIndex == columns - 1) 0 else halfSpacingPx
        row?.addView(filler, fillerLp)
      }
    }
  }

  private class CarouselHolder(view: View) : RecyclerView.ViewHolder(view) {
    val nameText: TextView = view.findViewById(R.id.game_cover_name_text)
    val convertWarningText: TextView = view.findViewById(R.id.game_cover_convert_warning_text)
    val coverImage: ImageView = view.findViewById(R.id.game_cover_image)
    var shade = -1
  }

  /*
   * Coverflow: one horizontal row snapped to the middle cover, the rest
   * shrinking and fading with distance. With enough games it loops, by
   * reporting a huge item count and wrapping positions back onto the list.
   */
  private inner class CarouselAdapter(val games: List<GameEntry>) :
    RecyclerView.Adapter<CarouselHolder>() {
    val loops = games.size >= CAROUSEL_MIN_LOOP_SIZE
    var itemWidthPx = 0
    /*
     * Every cover scrolling in is a rebind; resolving it once keeps the
     * custom/persisted-cover file checks off the UI thread mid-fling.
     */
    private val coverModels = HashMap<Int, Any?>()

    override fun getItemCount(): Int = if (loops) Int.MAX_VALUE else games.size

    fun gameAt(position: Int): GameEntry = games[position % games.size]

    /* The adapter position that shows games[index], near the middle when looping. */
    fun positionOf(index: Int): Int {
      if (!loops) return index
      val middle = Int.MAX_VALUE / 2
      return middle - middle % games.size + index
    }

    override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): CarouselHolder {
      val view = layoutInflater.inflate(R.layout.item_game_cover, parent, false)
      view.layoutParams = RecyclerView.LayoutParams(
        itemWidthPx.coerceAtLeast(1),
        ViewGroup.LayoutParams.WRAP_CONTENT
      )
      val holder = CarouselHolder(view)
      /* Two lines always, so the row height does not jump while scrolling. */
      holder.nameText.minLines = 2
      holder.nameText.visibility = if (showCoverTitles) View.VISIBLE else View.GONE
      /* Keep the side tilt from stretching the near edge too much. */
      view.cameraDistance = 4000f * resources.displayMetrics.density
      view.setOnFocusChangeListener { focused, hasFocus ->
        if (hasFocus) {
          centerCarouselChild(focused, smooth = true)
          scrollIntoView(gamesCarousel)
        }
      }
      return holder
    }

    override fun onBindViewHolder(holder: CarouselHolder, position: Int) {
      val game = gameAt(position)
      val lp = holder.itemView.layoutParams
      if (lp.width != itemWidthPx) {
        lp.width = itemWidthPx
        holder.itemView.layoutParams = lp
      }
      holder.nameText.text = game.title
      bindConvertibleWarning(holder.convertWarningText, game)
      holder.itemView.setOnClickListener { view ->
        /*
         * A tap on a side cover brings it to the middle; the middle one
         * launches. A controller press always launches, since focus
         * already scrolled the cover in.
         */
        if (!view.isInTouchMode || isCarouselChildCentered(view)) {
          launchGame(game)
        } else {
          centerCarouselChild(view, smooth = true)
        }
      }
      holder.itemView.setOnLongClickListener { showGameContextMenu(game); true }
      val index = position % games.size
      val model = if (coverModels.containsKey(index)) {
        coverModels[index]
      } else {
        resolveCoverModel(game).also { coverModels[index] = it }
      }
      holder.shade = -1
      bindCoverArt(holder.coverImage, game, model)
    }
  }

  private fun setupCarousel() {
    carouselLayoutManager = object : LinearLayoutManager(this, HORIZONTAL, false) {
      /*
       * Side covers are pulled in toward the middle, so ones laid out past
       * the edges are on screen. Lay out two covers' worth beyond each edge,
       * which also starts their art loading before they arrive.
       */
      override fun calculateExtraLayoutSpace(state: RecyclerView.State, extraLayoutSpace: IntArray) {
        val extra = 2 * (carouselAdapter?.itemWidthPx ?: 0)
        extraLayoutSpace[0] = extra
        extraLayoutSpace[1] = extra
      }
    }
    gamesCarousel.layoutManager = carouselLayoutManager
    gamesCarousel.itemAnimator = null
    gamesCarousel.setItemViewCacheSize(8)
    carouselSnapHelper.attachToRecyclerView(gamesCarousel)
    gamesCarousel.addOnScrollListener(object : RecyclerView.OnScrollListener() {
      override fun onScrolled(recyclerView: RecyclerView, dx: Int, dy: Int) {
        applyCarouselTransforms()
      }

      override fun onScrollStateChanged(recyclerView: RecyclerView, newState: Int) {
        if (newState == RecyclerView.SCROLL_STATE_IDLE) {
          rememberCarouselCenter()
          applyCarouselTransforms()
        }
      }
    })
    /* Rebinds (resize, cover art arriving) attach children without a scroll callback. */
    gamesCarousel.addOnChildAttachStateChangeListener(
      object : RecyclerView.OnChildAttachStateChangeListener {
        override fun onChildViewAttachedToWindow(view: View) {
          gamesCarousel.postOnAnimation { applyCarouselTransforms() }
        }

        override fun onChildViewDetachedFromWindow(view: View) {}
      }
    )
    /* Its width, or the room above it (search shown, header changed), changed the cover size. */
    gamesCarousel.addOnLayoutChangeListener { _, left, top, right, _, oldLeft, oldTop, oldRight, _ ->
      if ((right - left != oldRight - oldLeft || top != oldTop) && right > left) {
        gamesCarousel.post { sizeCarouselItems() }
      }
    }
  }

  private fun renderCarousel(games: List<GameEntry>) {
    val adapter = CarouselAdapter(games)
    adapter.itemWidthPx = carouselAdapter?.itemWidthPx ?: 0
    carouselAdapter = adapter
    /*
     * Attached by sizeCarouselItems once the width is known: unsized items
     * would be 1px wide, and a looping adapter would inflate a thousand of
     * them to fill the row. A carousel just made visible gets there through
     * its layout-change listener.
     */
    gamesCarousel.adapter = null
    sizeCarouselItems()
  }

  /*
   * Sized to the room left on screen under the header, not the RecyclerView:
   * the library sits in a vertical scroll view, so the carousel has no height
   * to fill. The selected cover and its name then fit without scrolling the
   * page, down to 4:3 handhelds and phones held sideways.
   */
  private fun sizeCarouselItems() {
    val adapter = carouselAdapter ?: return
    val rvWidth = gamesCarousel.width
    if (rvWidth <= 0) return
    val landscape = resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE
    val titleBlock = if (showCoverTitles) dp(70) else dp(14)
    val available = carouselAvailableHeight()
    /* The row is the item grown by CAROUSEL_CENTER_SCALE, plus 8dp above and below. */
    val itemHeight = ((available - dp(16)) / CAROUSEL_CENTER_SCALE).toInt()
    val widthFromHeight = ((itemHeight - titleBlock) * 2 / 3) + dp(12)
    val widthFromWidth = (rvWidth * (if (landscape) 0.30f else 0.55f)).toInt()
    val itemWidth = maxOf(dp(96), minOf(widthFromHeight, widthFromWidth))
    val sidePad = maxOf(0, (rvWidth - itemWidth) / 2)
    /* Room for the centered cover to grow past its slot without clipping. */
    val itemHeightEstimate = (itemWidth - dp(12)) * 3 / 2 + titleBlock
    val vertPad = dp(8) + (itemHeightEstimate * (CAROUSEL_CENTER_SCALE - 1f) / 2f).toInt()
    if (gamesCarousel.paddingLeft != sidePad || gamesCarousel.paddingTop != vertPad) {
      gamesCarousel.setPadding(sidePad, vertPad, sidePad, vertPad)
    }
    val resized = itemWidth != adapter.itemWidthPx
    if (resized) {
      adapter.itemWidthPx = itemWidth
      if (gamesCarousel.adapter === adapter) adapter.notifyDataSetChanged()
    }
    if (gamesCarousel.adapter !== adapter) {
      gamesCarousel.adapter = adapter
      scrollCarouselToRemembered()
    } else if (resized) {
      scrollCarouselToRemembered()
    }
  }

  /* From the carousel's top to the bottom of the visible page, less the card's bottom padding. */
  private fun carouselAvailableHeight(): Int {
    val viewport = libraryScroll.height - libraryScroll.paddingTop - libraryScroll.paddingBottom
    if (viewport <= 0) return (resources.displayMetrics.heightPixels * 0.6f).toInt()
    var top = 0
    var view: View = gamesCarousel
    while (view !== libraryScroll) {
      top += view.top
      view = view.parent as? View ?: break
    }
    top -= libraryScroll.paddingTop
    val below = findViewById<View>(R.id.library_card_content).paddingBottom + dp(14)
    return maxOf(dp(220), viewport - top - below)
  }

  /*
   * A cover focused with a controller is scrolled to the middle of the page,
   * so it is never left half off screen (the scroll view's own focus scroll
   * moves only as far as the unscaled cover's edge).
   */
  private fun scrollIntoView(view: View) {
    libraryScroll.post {
      if (!view.isAttachedToWindow) return@post
      var top = 0
      var v: View = view
      while (v !== libraryScroll) {
        top += v.top
        v = v.parent as? View ?: return@post
      }
      val viewport = libraryScroll.height - libraryScroll.paddingTop - libraryScroll.paddingBottom
      val target = if (view.height >= viewport) {
        top - libraryScroll.paddingTop - dp(8)
      } else {
        top + view.height / 2 - libraryScroll.paddingTop - viewport / 2
      }
      libraryScroll.smoothScrollTo(0, maxOf(0, target))
    }
  }

  private fun scrollCarouselToRemembered() {
    val adapter = carouselAdapter ?: return
    val index = adapter.games.indexOfFirst { it.uri.toString() == carouselCenteredUri }
      .coerceAtLeast(0)
    /* The offset is from the start padding, which is what centers an item. */
    carouselLayoutManager.scrollToPositionWithOffset(adapter.positionOf(index), 0)
    gamesCarousel.post { applyCarouselTransforms() }
  }

  private fun rememberCarouselCenter() {
    val adapter = carouselAdapter ?: return
    val snap = carouselSnapHelper.findSnapView(carouselLayoutManager) ?: return
    val position = gamesCarousel.getChildAdapterPosition(snap)
    if (position == RecyclerView.NO_POSITION) return
    val uri = adapter.gameAt(position).uri.toString()
    if (uri != carouselCenteredUri) {
      carouselCenteredUri = uri
      prefs.edit().putString("library_carousel_uri", uri).apply()
    }
  }

  private fun isCarouselChildCentered(child: View): Boolean {
    val childCenter = (child.left + child.right) / 2
    return kotlin.math.abs(childCenter - gamesCarousel.width / 2) < child.width / 2
  }

  private fun centerCarouselChild(child: View, smooth: Boolean) {
    val dx = (child.left + child.right) / 2 - gamesCarousel.width / 2
    if (dx == 0) return
    if (smooth) {
      gamesCarousel.smoothScrollBy(dx, 0, DecelerateInterpolator(1.5f), CAROUSEL_CENTER_SCROLL_MS)
    } else {
      gamesCarousel.scrollBy(dx, 0)
    }
  }

  /*
   * Coverflow look, all driven by t, a cover's distance from the middle in
   * slots. The middle cover is enlarged, lifted and flat with its title;
   * the rest shrink, darken, turn toward it and stack up behind it. Every
   * term is smooth in t so nothing steps as covers pass the middle.
   */
  private fun applyCarouselTransforms() {
    val width = gamesCarousel.width
    if (width <= 0) return
    val centerX = width / 2f
    val itemWidth = carouselAdapter?.itemWidthPx?.takeIf { it > 0 }?.toFloat() ?: return
    val lift = dp(16).toFloat()
    for (i in 0 until gamesCarousel.childCount) {
      val child = gamesCarousel.getChildAt(i)
      val holder = gamesCarousel.getChildViewHolder(child) as? CarouselHolder ?: continue
      val dx = (child.left + child.right) / 2f - centerX
      val side = Math.signum(dx)
      val t = kotlin.math.abs(dx) / itemWidth
      val near = minOf(1f, t)
      val eased = near * near * (3f - 2f * near)
      val focus = 1f - eased

      val scale = CAROUSEL_SIDE_SCALE + (CAROUSEL_CENTER_SCALE - CAROUSEL_SIDE_SCALE) * focus
      child.scaleX = scale
      child.scaleY = scale
      child.rotationY = -side * CAROUSEL_SIDE_TILT_DEGREES * eased
      /*
       * Where the cover is drawn, in slots: the neighbours sit 0.75 out
       * and the rest every 0.5 after, so they overlap like a stack. Its
       * slope is 1 at the middle (the centre cover tracks the finger) and
       * 0.5 from one slot out, with no kink in between.
       */
      val drawnAt = 0.5f * t + 0.25f * (1f - (1f - near) * (1f - near))
      child.translationX = side * (drawnAt - t) * itemWidth
      /* Strictly falling with distance, so inner covers draw over outer ones. */
      child.translationZ = lift / (1f + t)

      val textAlpha = (1f - minOf(1f, t * 1.5f)).let { it * it }
      holder.nameText.alpha = textAlpha
      holder.convertWarningText.alpha = textAlpha

      val brightness = CAROUSEL_SIDE_BRIGHTNESS + (1f - CAROUSEL_SIDE_BRIGHTNESS) * focus
      val shade = (brightness * 255f).toInt().coerceIn(0, 255)
      if (shade != holder.shade) {
        holder.shade = shade
        if (shade >= 255) {
          holder.coverImage.clearColorFilter()
        } else {
          holder.coverImage.setColorFilter(Color.rgb(shade, shade, shade), PorterDuff.Mode.MULTIPLY)
        }
      }
    }
  }

  private fun resolveCoverGridColumns(): Int {
    val widthDp = resources.configuration.screenWidthDp
    val heightDp = resources.configuration.screenHeightDp
    val suggested = (widthDp / 180).coerceIn(2, 4)
    var columns = if (resources.configuration.orientation == Configuration.ORIENTATION_LANDSCAPE) {
      maxOf(3, suggested)
    } else {
      suggested
    }
    /*
     * More columns until a focused cover (grown by COVER_FOCUS_SCALE) and its
     * name fit on screen: on a 4:3 handheld three columns made covers taller
     * than the page.
     */
    if (heightDp > 0) {
      val contentDp = widthDp - (if (compactLayout) 48 else 72)
      val titleDp = if (showCoverTitles) 64 else 16
      while (columns < 8) {
        val cellDp = contentDp.toFloat() / columns
        if ((cellDp - 12) * 1.5f * COVER_FOCUS_SCALE + titleDp <= heightDp - 48) break
        columns++
      }
    }
    return columns
  }

  private fun bindCoverArt(
    coverView: ImageView,
    game: GameEntry,
    model: Any? = resolveCoverModel(game),
  ) {
    /*
     * The carousel recycles views: a load still running for the game this
     * view showed before would land on this one. Only a new load cancels it,
     * so a game with no cover has to.
     */
    coverView.dispose()
    val tag = game.uri.toString()
    coverView.tag = tag
    showCoverPlaceholder(coverView)
    if (model != null) {
      loadCoverArtIntoView(coverView, model, tag)
    }
  }

  /*
   * A custom or persisted cover file, a box-art URL, the title image from the
   * game's own executable, or null for the placeholder. Box art is matched by
   * the file's name, then by the name in the executable's certificate.
   */
  private fun resolveCoverModel(game: GameEntry): Any? {
    val customFile = getCustomCoverFile(game)
    if (customFile.exists()) {
      return customFile
    }

    /*
     * An arcade release and its Xbox port share a name (OutRun 2, Crazy
     * Taxi 3) but not art, so a Chihiro entry's cover is cached apart.
     */
    val chihiro = isChihiroEntry(game)
    val key = (if (chihiro) "chihiro " else "") + normalizeCoverKey(game.title)
    val persistedFile = getPersistedCoverFile(key)
    if (persistedFile.exists() && persistedFile.length() > 0L) {
      return persistedFile
    }

    if (boxArtLookupEnabled) {
      val chihiroUrl = if (chihiro) lookupChihiroCoverUrl(game.title) else null
      /*
       * Never a fuzzy guess at Xbox art for an arcade game: "Mahjong Fight
       * Club" scores as Fight Club. The aliases cover the real near-misses.
       */
      val url = boxArtCache[key]
        ?: chihiroUrl
        ?: lookupBoxArtUrl(game.title, game.xbeTitle, fuzzy = !chihiro)
      if (url != null) {
        boxArtCache[key] = url
        persistDownloadedCoverAsync(key, url)
        return url
      }
    }

    return game.xbeIcon?.takeIf { it.isFile }
  }

  private fun loadCoverArtIntoView(coverView: ImageView, model: Any, tag: String) {
    coverView.load(model) {
      crossfade(true)
      placeholder(R.drawable.ic_xemu_image_placeholder)
      error(R.drawable.ic_xemu_image_placeholder)
      listener(
        onSuccess = { _, _ ->
          if (coverView.tag == tag) {
            coverView.background = null
          }
        },
        onError = { _, _ ->
          if (coverView.tag == tag) {
            showCoverPlaceholder(coverView)
          }
        }
      )
    }
  }

  private fun showCoverPlaceholder(coverView: ImageView) {
    val backgroundRes = if (coverView.id == R.id.game_list_cover_image) {
      R.drawable.game_list_cover_background
    } else {
      R.drawable.game_cover_image_background
    }
    coverView.setBackgroundResource(backgroundRes)
    coverView.setImageResource(R.drawable.ic_xemu_image_placeholder)
  }

  private fun persistedCoversDir(): File = File(filesDir, "downloaded_covers")

  private fun getPersistedCoverFile(coverKey: String): File {
    val collapsed = collapseCoverKey(coverKey)
    val fileName = if (collapsed.isNotEmpty()) {
      collapsed
    } else {
      "cover_" + Integer.toHexString(coverKey.hashCode())
    }
    return File(persistedCoversDir(), "$fileName.png")
  }

  private fun persistDownloadedCoverAsync(coverKey: String, url: String) {
    val target = getPersistedCoverFile(coverKey)
    if ((target.exists() && target.length() > 0L) || !persistedCoverWrites.add(coverKey)) {
      return
    }

    try {
      coverPersistenceExecutor.execute {
        var connection: HttpURLConnection? = null
        try {
          val dir = persistedCoversDir()
          if (!dir.exists() && !dir.mkdirs()) {
            return@execute
          }

          val tempFile = File(dir, "${target.name}.tmp")
          connection = URL(url).openConnection() as? HttpURLConnection
          connection?.connectTimeout = 5000
          connection?.readTimeout = 10000
          connection?.instanceFollowRedirects = true
          connection?.connect()
          val source = connection?.inputStream ?: URL(url).openStream()
          source.use { input ->
            FileOutputStream(tempFile).use { output ->
              input.copyTo(output)
            }
          }
          if (tempFile.length() <= 0L) {
            tempFile.delete()
            return@execute
          }
          if (target.exists()) {
            target.delete()
          }
          if (!tempFile.renameTo(target)) {
            FileInputStream(tempFile).use { input ->
              FileOutputStream(target).use { output ->
                input.copyTo(output)
              }
            }
            tempFile.delete()
          }
        } catch (_: IOException) {
        } finally {
          connection?.disconnect()
          persistedCoverWrites.remove(coverKey)
        }
      }
    } catch (_: RuntimeException) {
      persistedCoverWrites.remove(coverKey)
    }
  }

  /*
   * A Chihiro netboot image is a .bin; every other supported extension is a
   * disc image for the console.
   */
  private fun isChihiroEntry(game: GameEntry): Boolean =
    game.relativePath.substringAfterLast('.', "").equals("bin", ignoreCase = true)

  private fun lookupChihiroCoverUrl(title: String): String? {
    ensureCoverIndexLoaded()
    val collapsed = collapseCoverKey(normalizeLookupTitle(title))
    if (collapsed.isBlank()) {
      return null
    }
    return chihiroCoverIndex[collapsed]
  }

  private fun lookupBoxArtUrl(
    title: String,
    certificateTitle: String? = null,
    fuzzy: Boolean = true,
  ): String? {
    ensureCoverIndexLoaded()
    val candidates = linkedSetOf<String>()
    val cleanTitle = normalizeLookupTitle(title)
    val normalizedTitle = normalizeCoverKey(cleanTitle)
    if (normalizedTitle.isBlank()) {
      return null
    }
    if (boxArtMisses.contains(normalizedTitle)) {
      return null
    }
    addCoverLookupCandidates(candidates, title)
    addCoverLookupCandidates(candidates, cleanTitle)
    addCoverLookupCandidates(candidates, cleanTitle.replace(":", ""))
    addCoverLookupCandidates(candidates, cleanTitle.substringBefore(" - ").trim())
    addCoverLookupCandidates(candidates, cleanTitle.substringBefore(":").trim())

    for (key in candidates) {
      val found = coverIndex[key]
      if (!found.isNullOrBlank()) {
        return found
      }
    }

    for (key in candidates) {
      val collapsed = collapseCoverKey(key)
      if (collapsed.isBlank()) {
        continue
      }
      val found = coverCollapsedIndex[collapsed]
      if (!found.isNullOrBlank()) {
        coverIndex.putIfAbsent(key, found)
        return found
      }
    }

    /* The executable's own name before a fuzzy guess at the file's. */
    certificateTitle?.let(::lookupCertificateCoverUrl)?.let { return it }

    val fuzzyMatch = if (fuzzy) findClosestCoverUrl(candidates) else null
    if (!fuzzyMatch.isNullOrBlank()) {
      for (key in candidates) {
        coverIndex.putIfAbsent(key, fuzzyMatch)
        val collapsed = collapseCoverKey(key)
        if (collapsed.isNotBlank()) {
          coverCollapsedIndex.putIfAbsent(collapsed, fuzzyMatch)
        }
      }
      return fuzzyMatch
    }

    /* A miss without the fuzzy pass says nothing about a lookup with it. */
    if (fuzzy) {
      boxArtMisses.add(normalizedTitle)
    }
    return null
  }

  private fun addCoverLookupCandidates(out: MutableSet<String>, raw: String) {
    if (raw.isBlank()) {
      return
    }
    val normalized = normalizeCoverKey(raw)
    if (normalized.isBlank()) {
      return
    }
    out.add(normalized)
    out.add(stripTrailingRegion(normalized))
  }

  private fun ensureCoverIndexLoaded() {
    if (coverIndexLoaded) {
      return
    }
    synchronized(coverIndexLock) {
      if (coverIndexLoaded) {
        return
      }
      try {
        /* The newest list Download covers again fetched, else the one in the app. */
        val fetched = fetchedCoverListFile().takeIf { it.isFile && it.length() > 0L }
        val lines = fetched?.readLines()
          ?: assets.open("X1_Covers.txt").bufferedReader().use { it.readLines() }
        coverFileNames.clear()
        val seenEntries = HashSet<String>()
        for (line in lines) {
          val fileName = line.trim()
          if (fileName.isEmpty() || !fileName.endsWith(".png", ignoreCase = true)) {
            continue
          }
          val gameName = fileName.removeSuffix(".png").trim()
          val encoded = URLEncoder.encode(fileName, "UTF-8").replace("+", "%20")
          val url = coverRepoBaseUrl + encoded
          coverFileNames.add(fileName)

          val exactKey = normalizeCoverKey(gameName)
          val strippedKey = stripTrailingRegion(exactKey)
          if (exactKey.isNotEmpty()) {
            coverIndex.putIfAbsent(exactKey, url)
          }
          if (strippedKey.isNotEmpty()) {
            coverIndex.putIfAbsent(strippedKey, url)
          }
          val canonical = if (strippedKey.isNotEmpty()) strippedKey else exactKey
          val collapsed = collapseCoverKey(canonical)
          if (collapsed.isNotEmpty()) {
            coverCollapsedIndex.putIfAbsent(collapsed, url)
          }
          val mainTitle = collapseCoverKey(canonical.substringBefore(" - ").substringBefore(":"))
          if (mainTitle.isNotEmpty() && mainTitle != collapsed) {
            val existing = coverMainTitleIndex[mainTitle]
            coverMainTitleIndex[mainTitle] =
              if (existing == null || existing == collapsed) collapsed else ""
          }
          if (canonical.isNotEmpty() && seenEntries.add("$canonical|$url")) {
            val tokens = tokenizeCoverKey(canonical)
            coverEntries.add(
              CoverEntry(
                collapsed = collapsed,
                tokens = tokens,
                numericTokens = tokens.filterTo(HashSet()) { token -> token.any(Char::isDigit) },
                url = url
              )
            )
          }
        }
      } catch (_: Exception) {
        // Keep empty index; grid will show placeholders if the asset is unavailable.
      }
      /*
       * Outside the read above: the Chihiro aliases are built from a table
       * in this file, so they should still resolve even if the bundled
       * index cannot be read.
       */
      for ((fileName, aliases) in chihiroCoverAliases) {
        val encoded = URLEncoder.encode(fileName, "UTF-8").replace("+", "%20")
        val url = coverRepoBaseUrl + encoded
        for (alias in aliases) {
          val key = collapseCoverKey(alias)
          if (key.isNotEmpty()) {
            chihiroCoverIndex[key] = url
          }
        }
      }
      coverIndexLoaded = true
    }
  }

  private fun normalizeLookupTitle(input: String): String {
    var title = input.trim()
    title = title.replace('_', ' ')
    title = title.replace(Regex("\\[[^\\]]*\\]"), " ")
    title = title.replace(Regex("\\([^\\)]*\\)"), " ")
    title = title.replace(Regex("\\s+"), " ").trim()
    return title
  }

  private fun normalizeCoverKey(input: String): String {
    var title = input.lowercase(Locale.ROOT).trim()
    title = title.replace('_', ' ')
    title = title.replace('\u2019', '\'')
    title = title.replace("’", "'")
    title = title.replace(Regex("\\s+"), " ")
    return title
  }

  private fun stripTrailingRegion(input: String): String {
    return input.replace(Regex("\\s*\\([^\\)]*\\)\\s*$"), "").trim()
  }

  private fun collapseCoverKey(input: String): String {
    return normalizeCoverKey(input).replace(Regex("[^a-z0-9]+"), "")
  }

  /*
   * A cover for the name in a game's XBE certificate. Exact matches only: the
   * certificate names the game outright, and a short name like "Halo" would
   * fuzzy-match a sequel's cover.
   */
  private fun lookupCertificateCoverUrl(certificateTitle: String): String? {
    val candidates = linkedSetOf<String>()
    addCoverLookupCandidates(candidates, certificateTitle)
    addCoverLookupCandidates(candidates, certificateTitle.replace(":", ""))
    for (key in candidates) {
      coverIndex[key]?.let { return it }
    }
    for (key in candidates) {
      val collapsed = collapseCoverKey(key)
      if (collapsed.isBlank()) {
        continue
      }
      coverCollapsedIndex[collapsed]?.let { return it }
      coverMainTitleIndex[collapsed]
        ?.takeIf { it.isNotEmpty() }
        ?.let { coverCollapsedIndex[it] }
        ?.let { return it }
    }
    return null
  }

  private fun tokenizeCoverKey(input: String): Set<String> {
    return normalizeCoverKey(input)
      .replace(Regex("[^a-z0-9]+"), " ")
      .split(' ')
      .asSequence()
      .map { it.trim() }
      .filter { it.length >= 2 }
      .filter { it !in titleStopWords }
      .toSet()
  }

  private fun findClosestCoverUrl(candidates: Set<String>): String? {
    var bestUrl: String? = null
    var bestScore = 0
    for (candidate in candidates) {
      val collapsed = collapseCoverKey(candidate)
      val tokens = tokenizeCoverKey(candidate)
      if (collapsed.isBlank() || tokens.isEmpty()) {
        continue
      }
      val numericTokens = tokens.filterTo(HashSet()) { token -> token.any(Char::isDigit) }
      for (entry in coverEntries) {
        val score = scoreCoverMatch(collapsed, tokens, numericTokens, entry)
        if (score > bestScore) {
          bestScore = score
          bestUrl = entry.url
        }
      }
    }
    return if (bestScore >= 55) bestUrl else null
  }

  private fun scoreCoverMatch(
    candidateCollapsed: String,
    candidateTokens: Set<String>,
    candidateNumericTokens: Set<String>,
    entry: CoverEntry
  ): Int {
    if (candidateCollapsed == entry.collapsed) {
      return 100
    }

    if (candidateNumericTokens.isNotEmpty() &&
      entry.numericTokens.isNotEmpty() &&
      candidateNumericTokens != entry.numericTokens
    ) {
      return 0
    }

    val overlapCount = candidateTokens.count { token -> entry.tokens.contains(token) }
    if (overlapCount == 0) {
      return 0
    }

    val maxTokenCount = maxOf(candidateTokens.size, entry.tokens.size)
    var score = (overlapCount * 70) / maxTokenCount

    /*
     * Every word of the cover's name is in the game's, the game's only adding
     * words such as a publisher: "Nickelodeon The SpongeBob SquarePants
     * Movie" is "SpongeBob SquarePants - The Movie". Not when the game has
     * a number the cover lacks (a sequel).
     */
    if (entry.tokens.size >= 2 &&
      candidateTokens.containsAll(entry.tokens) &&
      entry.numericTokens.containsAll(candidateNumericTokens)
    ) {
      return minOf(95, 60 + entry.tokens.size * 5)
    }

    if (candidateCollapsed.contains(entry.collapsed) || entry.collapsed.contains(candidateCollapsed)) {
      score += 20
    }

    val lengthDelta = kotlin.math.abs(candidateCollapsed.length - entry.collapsed.length)
    if (lengthDelta <= 4) {
      score += 10
    } else if (lengthDelta <= 10) {
      score += 5
    }

    return score
  }

  private fun showIsoConversionPicker() {
    if (isConvertingIso) {
      Toast.makeText(this, getString(R.string.library_convert_busy), Toast.LENGTH_SHORT).show()
      return
    }

    val isoGames = currentGames.filter { game -> isConvertibleIso(game) }
    if (isoGames.isEmpty()) {
      Toast.makeText(this, getString(R.string.library_convert_none), Toast.LENGTH_SHORT).show()
      return
    }

    val labels = isoGames.map { game ->
      "${game.title}\n${game.relativePath}"
    }.toTypedArray()

    val dp = resources.displayMetrics.density
    lateinit var convertDialog: androidx.appcompat.app.AlertDialog

    val buttonList = LinearLayout(this).apply {
      orientation = LinearLayout.VERTICAL
      setPadding((20 * dp).toInt(), (12 * dp).toInt(), (20 * dp).toInt(), 0)
      labels.forEachIndexed { i, label ->
        addView(MaterialButton(this@GameLibraryActivity, null,
          com.google.android.material.R.attr.materialButtonOutlinedStyle).apply {
          text = label
          isAllCaps = false
          layoutParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
          ).also { lp -> lp.bottomMargin = (8 * dp).toInt() }
          setOnClickListener {
            convertDialog.dismiss()
            confirmIsoConversion(isoGames[i])
          }
        })
      }
    }

    convertDialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.library_convert_pick_title)
      .setView(buttonList)
      .setNegativeButton(android.R.string.cancel, null)
      .create()
    convertDialog.show()
  }

  private fun confirmIsoConversion(game: GameEntry) {
    val folderUri = gamesFolderUri
    if (folderUri == null) {
      Toast.makeText(this, getString(R.string.library_no_folder), Toast.LENGTH_SHORT).show()
      return
    }
    if (!hasPersistedWritePermission(folderUri)) {
      Toast.makeText(
        this,
        getString(R.string.library_convert_write_permission),
        Toast.LENGTH_LONG
      ).show()
      pickGamesFolder.launch(folderUri)
      return
    }

    val root = DocumentFile.fromTreeUri(this, folderUri)
    val parent = root?.let { resolveParentDirectory(it, game.relativePath) }
    if (parent == null) {
      Toast.makeText(this, getString(R.string.library_convert_resolve_failed), Toast.LENGTH_LONG).show()
      return
    }

    val sourceName = game.relativePath.substringAfterLast('/')
    val outputName = buildXisoFileName(sourceName)
    val existing = parent.findFile(outputName)
    if (existing != null && existing.isDirectory) {
      Toast.makeText(this, getString(R.string.library_convert_create_output_failed), Toast.LENGTH_LONG).show()
      return
    }

    MaterialAlertDialogBuilder(this)
      .setTitle(R.string.library_convert_confirm_title)
      .setMessage(getString(R.string.library_convert_confirm_message, outputName))
      .setPositiveButton(R.string.library_convert_action) { _, _ ->
        if (existing != null) {
          MaterialAlertDialogBuilder(this)
            .setTitle(R.string.library_convert_overwrite_title)
            .setMessage(getString(R.string.library_convert_overwrite_message, outputName))
            .setPositiveButton(R.string.library_convert_action) { _, _ ->
              startIsoConversion(game, outputName, overwrite = true)
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
        } else {
          startIsoConversion(game, outputName, overwrite = false)
        }
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun startIsoConversion(game: GameEntry, outputName: String, overwrite: Boolean) {
    if (isConvertingIso) {
      Toast.makeText(this, getString(R.string.library_convert_busy), Toast.LENGTH_SHORT).show()
      return
    }
    if (!XisoConverterNative.isAvailable()) {
      Toast.makeText(this, getString(R.string.library_convert_unavailable), Toast.LENGTH_LONG).show()
      return
    }

    isConvertingIso = true
    updateConvertButtonState()
    convertProgressBar.progress = 0
    convertProgressBar.visibility = View.VISIBLE
    loadingText.text = getString(R.string.library_converting_game_percent, game.title, 0)
    loadingText.visibility = View.VISIBLE

    val onProgress = { percent: Int ->
      runOnUiThread {
        convertProgressBar.progress = percent
        loadingText.text = getString(R.string.library_converting_game_percent, game.title, percent)
      }
    }

    Thread {
      val error = convertIsoToXisoInFolder(game, outputName, overwrite, onProgress)
      runOnUiThread {
        isConvertingIso = false
        convertProgressBar.visibility = View.GONE
        convertProgressBar.progress = 0
        setLoading(false, getString(R.string.library_loading_games))
        updateConvertButtonState()
        if (error == null) {
          val done = getString(R.string.library_convert_success, outputName)
          Toast.makeText(
            this,
            if (ChdWriterNative.isAvailable()) "$done\n${getString(R.string.library_chd_hint_after_xiso)}" else done,
            Toast.LENGTH_LONG
          ).show()
          loadGames()
        } else {
          Toast.makeText(
            this,
            getString(R.string.library_convert_failed, error),
            Toast.LENGTH_LONG
          ).show()
        }
      }
    }.start()
  }

  private fun convertIsoToXisoInFolder(
    game: GameEntry,
    outputName: String,
    overwrite: Boolean,
    onProgress: ((Int) -> Unit)? = null
  ): String? {
    val folderUri = gamesFolderUri ?: return getString(R.string.library_no_folder)
    val root = DocumentFile.fromTreeUri(this, folderUri)
      ?: return getString(R.string.library_convert_resolve_failed)
    val parent = resolveParentDirectory(root, game.relativePath)
      ?: return getString(R.string.library_convert_resolve_failed)

    val existing = parent.findFile(outputName)
    if (existing != null) {
      if (!overwrite) {
        return getString(R.string.library_convert_overwrite_message, outputName)
      }
      if (!existing.delete()) {
        return getString(R.string.library_convert_create_output_failed)
      }
    }

    val outputDoc = parent.createFile("application/octet-stream", outputName)
      ?: return getString(R.string.library_convert_create_output_failed)

    val stageDir = File(getExternalFilesDir(null) ?: filesDir, "xiso-convert")
    if (!stageDir.exists() && !stageDir.mkdirs()) {
      outputDoc.delete()
      return getString(R.string.library_convert_create_output_failed)
    }

    val token = System.currentTimeMillis()
    val inputTemp = File(stageDir, "input-$token.iso")
    val outputTemp = File(stageDir, "output-$token.xiso.iso")
    var success = false
    try {
      // Phase 1 (0-40%): copy input from SAF to local temp
      if (!copyUriToFile(game.uri, inputTemp, game.sizeBytes) { copyPercent ->
        onProgress?.invoke((copyPercent * 40) / 100)
      }) {
        return getString(R.string.library_convert_copy_input_failed)
      }
      onProgress?.invoke(40)

      // Phase 2 (40-90%): native XISO conversion
      val nativeProgressCallback = if (onProgress != null) {
        XisoProgressCallback { current, total ->
          val convertPercent = if (total > 0) (current * 100) / total else 0
          onProgress(40 + (convertPercent * 50) / 100)
        }
      } else null

      val nativeError = if (nativeProgressCallback != null) {
        XisoConverterNative.convertIsoToXiso(inputTemp.absolutePath, outputTemp.absolutePath, nativeProgressCallback)
      } else {
        XisoConverterNative.convertIsoToXiso(inputTemp.absolutePath, outputTemp.absolutePath)
      }
      // Free input temp space before output copy
      inputTemp.delete()

      if (!nativeError.isNullOrBlank()) {
        return nativeError
      }
      onProgress?.invoke(90)

      if (!outputTemp.exists() || outputTemp.length() <= 0L) {
        return "Converted image was empty"
      }

      // Phase 3 (90-100%): copy converted output back to SAF
      if (!copyFileToUri(outputTemp, outputDoc.uri) { copyPercent ->
        onProgress?.invoke(90 + (copyPercent * 10) / 100)
      }) {
        return getString(R.string.library_convert_copy_output_failed)
      }
      onProgress?.invoke(100)
      success = true
      return null
    } finally {
      if (!success) {
        outputDoc.delete()
      }
      inputTemp.delete()
      outputTemp.delete()
    }
  }

  /*
   * CHD (CHDBOY's writer, ChdWriterNative). An XISO holds only the game, so
   * its CHD is small; a full (Redump) ISO also carries the video partition
   * and the game partition's filler, which is random data that does not
   * compress, so its CHD comes out nearly the ISO's size. Those are offered
   * it only behind a warning that points at XISO first.
   */
  private fun canCompressToChd(game: GameEntry): Boolean {
    return ChdWriterNative.isAvailable() &&
      (game.discImageFormat == DiscImageFormat.XISO || game.discImageFormat == DiscImageFormat.REGULAR_ISO)
  }

  private fun buildChdFileName(sourceName: String): String {
    val lower = sourceName.lowercase(Locale.ROOT)
    val stem = if (lower.endsWith(".iso")) sourceName.dropLast(4) else sourceName.substringBeforeLast('.')
    return "$stem.chd"
  }

  private fun confirmChdConversion(game: GameEntry) {
    if (isConvertingIso) {
      Toast.makeText(this, getString(R.string.library_convert_busy), Toast.LENGTH_SHORT).show()
      return
    }
    if (game.discImageFormat == DiscImageFormat.REGULAR_ISO) {
      val builder = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
        .setTitle(R.string.library_chd_full_iso_title)
        .setMessage(R.string.library_chd_full_iso_message)
        .setNeutralButton(R.string.library_chd_anyway) { _, _ -> confirmChdOutput(game) }
        .setNegativeButton(android.R.string.cancel, null)
      if (XisoConverterNative.isAvailable()) {
        builder.setPositiveButton(R.string.library_chd_xiso_first) { _, _ -> confirmIsoConversion(game) }
      }
      builder.show()
      return
    }
    confirmChdOutput(game)
  }

  private fun confirmChdOutput(game: GameEntry) {
    val folderUri = gamesFolderUri
    if (folderUri == null) {
      Toast.makeText(this, getString(R.string.library_no_folder), Toast.LENGTH_SHORT).show()
      return
    }
    if (!hasPersistedWritePermission(folderUri)) {
      Toast.makeText(this, getString(R.string.library_convert_write_permission), Toast.LENGTH_LONG).show()
      pickGamesFolder.launch(folderUri)
      return
    }
    val root = DocumentFile.fromTreeUri(this, folderUri)
    val parent = root?.let { resolveParentDirectory(it, game.relativePath) }
    if (parent == null) {
      Toast.makeText(this, getString(R.string.library_convert_resolve_failed), Toast.LENGTH_LONG).show()
      return
    }
    val sourceName = game.relativePath.substringAfterLast('/')
    val outputName = buildChdFileName(sourceName)
    val existing = parent.findFile(outputName)
    if (existing != null && existing.isDirectory) {
      Toast.makeText(this, getString(R.string.library_convert_create_output_failed), Toast.LENGTH_LONG).show()
      return
    }

    val dp = resources.displayMetrics.density
    val deleteBox = com.google.android.material.checkbox.MaterialCheckBox(this).apply {
      text = getString(R.string.library_chd_delete_source, sourceName)
    }
    val body = LinearLayout(this).apply {
      orientation = LinearLayout.VERTICAL
      setPadding((24 * dp).toInt(), (8 * dp).toInt(), (24 * dp).toInt(), 0)
      addView(TextView(this@GameLibraryActivity).apply {
        text = getString(R.string.library_chd_confirm_message, outputName)
      })
      addView(deleteBox)
    }
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.library_chd_confirm_title)
      .setView(body)
      .setPositiveButton(R.string.library_chd_action) { _, _ ->
        val deleteSource = deleteBox.isChecked
        if (existing != null) {
          MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
            .setTitle(R.string.library_convert_overwrite_title)
            .setMessage(getString(R.string.library_convert_overwrite_message, outputName))
            .setPositiveButton(R.string.library_chd_action) { _, _ ->
              startChdConversion(game, outputName, overwrite = true, deleteSource = deleteSource)
            }
            .setNegativeButton(android.R.string.cancel, null)
            .show()
        } else {
          startChdConversion(game, outputName, overwrite = false, deleteSource = deleteSource)
        }
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun startChdConversion(game: GameEntry, outputName: String, overwrite: Boolean, deleteSource: Boolean) {
    if (isConvertingIso) {
      Toast.makeText(this, getString(R.string.library_convert_busy), Toast.LENGTH_SHORT).show()
      return
    }
    isConvertingIso = true
    updateConvertButtonState()
    /* A 7 GB image takes minutes: the screen staying on keeps it going. */
    window.addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    convertProgressBar.progress = 0
    convertProgressBar.visibility = View.VISIBLE
    loadingText.text = getString(R.string.library_chd_progress, game.title, 0)
    loadingText.visibility = View.VISIBLE
    loadingText.setOnClickListener {
      MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
        .setTitle(R.string.library_chd_stop_title)
        .setPositiveButton(R.string.library_chd_stop_action) { _, _ -> ChdWriterNative.cancel() }
        .setNegativeButton(android.R.string.cancel, null)
        .show()
    }

    Thread {
      var outputBytes = 0L
      val error = runCatching {
        writeChdInFolder(game, outputName, overwrite, deleteSource) { done, total ->
          val percent = if (total > 0) ((done * 100) / total).toInt() else 0
          runOnUiThread {
            convertProgressBar.progress = percent
            loadingText.text = getString(R.string.library_chd_progress, game.title, percent)
          }
        }.also { outputBytes = it.second }.first
      }.getOrElse { it.message ?: it.javaClass.simpleName }
      runOnUiThread {
        isConvertingIso = false
        window.clearFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        loadingText.setOnClickListener(null)
        loadingText.isClickable = false
        convertProgressBar.visibility = View.GONE
        convertProgressBar.progress = 0
        setLoading(false, getString(R.string.library_loading_games))
        updateConvertButtonState()
        when {
          error == null -> {
            val percent = if (game.sizeBytes > 0) ((outputBytes * 100) / game.sizeBytes).toInt() else 0
            Toast.makeText(
              this,
              getString(R.string.library_chd_success, outputName, formatSize(outputBytes), percent),
              Toast.LENGTH_LONG
            ).show()
            loadGames()
          }
          error == ChdWriterNative.CANCELLED ->
            Toast.makeText(this, getString(R.string.library_chd_cancelled), Toast.LENGTH_SHORT).show()
          else ->
            Toast.makeText(this, getString(R.string.library_convert_failed, error), Toast.LENGTH_LONG).show()
        }
      }
    }.start()
  }

  /* Returns (error or null, the CHD's size). Runs off the main thread. */
  private fun writeChdInFolder(
    game: GameEntry,
    outputName: String,
    overwrite: Boolean,
    deleteSource: Boolean,
    onProgress: (Long, Long) -> Unit,
  ): Pair<String?, Long> {
    val folderUri = gamesFolderUri ?: return getString(R.string.library_no_folder) to 0L
    val root = DocumentFile.fromTreeUri(this, folderUri)
      ?: return getString(R.string.library_convert_resolve_failed) to 0L
    val parent = resolveParentDirectory(root, game.relativePath)
      ?: return getString(R.string.library_convert_resolve_failed) to 0L

    val existing = parent.findFile(outputName)
    if (existing != null) {
      if (!overwrite) {
        return getString(R.string.library_convert_overwrite_message, outputName) to 0L
      }
      if (!existing.delete()) {
        return getString(R.string.library_convert_create_output_failed) to 0L
      }
    }
    val outputDoc = parent.createFile("application/octet-stream", outputName)
      ?: return getString(R.string.library_convert_create_output_failed) to 0L

    var success = false
    try {
      val source = contentResolver.openFileDescriptor(game.uri, "r")
        ?: return getString(R.string.library_chd_open_failed) to 0L
      val destination = runCatching { contentResolver.openFileDescriptor(outputDoc.uri, "rw") }.getOrNull()
      if (destination == null) {
        source.close()
        return getString(R.string.library_convert_create_output_failed) to 0L
      }
      val error = ChdWriterNative.convert(source, destination, game.title) { done, total -> onProgress(done, total) }
      if (error != null) {
        return error to 0L
      }
      success = true
      val size = outputDoc.length()
      if (deleteSource) {
        val sourceName = game.relativePath.substringAfterLast('/')
        val sourceDoc = parent.findFile(sourceName)
        if (sourceDoc != null && sourceDoc.isFile && sourceDoc.uri != outputDoc.uri) {
          runCatching { sourceDoc.delete() }
        }
      }
      return null to size
    } finally {
      if (!success) {
        runCatching { outputDoc.delete() }
      }
    }
  }

  private fun resolveParentDirectory(root: DocumentFile, relativePath: String): DocumentFile? {
    var dir = root
    val parts = relativePath
      .split('/')
      .map { part -> part.trim() }
      .filter { part -> part.isNotEmpty() }
    if (parts.size <= 1) {
      return dir
    }
    for (index in 0 until (parts.size - 1)) {
      val child = dir.findFile(parts[index]) ?: return null
      if (!child.isDirectory) {
        return null
      }
      dir = child
    }
    return dir
  }

  private fun copyUriToFile(
    uri: Uri,
    target: File,
    totalSize: Long = -1L,
    onProgress: ((Int) -> Unit)? = null,
  ): Boolean {
    return try {
      val input = contentResolver.openInputStream(uri) ?: return false
      input.use { stream ->
        FileOutputStream(target).use { output ->
          copyWithProgress(stream, output, totalSize, onProgress)
        }
      }
      true
    } catch (_: IOException) {
      false
    }
  }

  private fun copyFileToUri(
    source: File,
    targetUri: Uri,
    onProgress: ((Int) -> Unit)? = null,
  ): Boolean {
    return try {
      val totalSize = source.length()
      val output = contentResolver.openOutputStream(targetUri, "w") ?: return false
      FileInputStream(source).use { input ->
        output.use { stream ->
          copyWithProgress(input, stream, totalSize, onProgress)
        }
      }
      true
    } catch (_: IOException) {
      false
    }
  }

  private fun copyWithProgress(
    input: InputStream,
    output: OutputStream,
    totalSize: Long,
    onProgress: ((Int) -> Unit)?,
  ) {
    val buffer = ByteArray(128 * 1024)
    var bytesCopied = 0L
    var lastPercent = -1
    while (true) {
      val bytes = input.read(buffer)
      if (bytes < 0) break
      output.write(buffer, 0, bytes)
      bytesCopied += bytes
      if (totalSize > 0 && onProgress != null) {
        val percent = ((bytesCopied * 100) / totalSize).toInt().coerceAtMost(100)
        if (percent != lastPercent) {
          lastPercent = percent
          onProgress(percent)
        }
      }
    }
  }

  private fun bindConvertibleWarning(view: TextView, game: GameEntry) {
    view.visibility = if (game.discImageFormat == DiscImageFormat.REGULAR_ISO) {
      View.VISIBLE
    } else {
      View.GONE
    }
  }

  private fun buildGameSizeText(game: GameEntry): CharSequence {
    return getString(R.string.library_game_size, formatSize(game.sizeBytes))
  }

  private fun isConvertibleIso(game: GameEntry): Boolean {
    return game.discImageFormat == DiscImageFormat.REGULAR_ISO
  }

  private fun buildXisoFileName(sourceName: String): String {
    val lower = sourceName.lowercase(Locale.ROOT)
    val stem = if (lower.endsWith(".iso")) sourceName.dropLast(4) else sourceName
    return "$stem.xiso.iso"
  }

  private fun launchGame(game: GameEntry) {
    persistUriPermission(game.uri)

    // Chihiro wants a directory of loose game files rather than a disc image:
    // the emulator scans it to build the mbfs FATX and to read boot.id. A
    // prebuilt mbfs .bin is unpacked into that shape first, once, and reused.
    // The hakuX core boots one from its own hard disk instead (HakuxLaunch.launchChihiro).
    val hakux = HakuxLaunch.coreFor(this, game.relativePath) == HakuxLaunch.CORE_HAKUX
    if (isFatxImageGame(game)) {
      prepareChihiroGameFolder(game, hakux)
      return
    }

    startGame(game, dvdUri = game.uri.toString(), dvdPath = null)
  }

  private fun startGame(game: GameEntry, dvdUri: String?, dvdPath: String?, chihiroDir: File? = null) {
    // Cloud saves: the cloud's newer saves for this game first, within a few seconds, and
    // no background sync left writing to the HDD.
    if (CloudSaves.needsLaunchCheck(this)) {
      val title = game.titleId.takeIf { it != 0L }?.let(::cloudTitle)
      if (title != null && CloudSaves.isEnabled(this, title)) {
        Toast.makeText(this, R.string.cloud_saves_checking, Toast.LENGTH_SHORT).show()
      }
      Thread {
        CloudSaves.beforeLaunch(this, title)
        runOnUiThread { if (!isFinishing && !isDestroyed) startGameNow(game, dvdUri, dvdPath, chihiroDir) }
      }.start()
      return
    }
    startGameNow(game, dvdUri, dvdPath, chihiroDir)
  }

  private fun cloudTitle(id: Long) = String.format(java.util.Locale.ROOT, "%08x", id)

  private fun startGameNow(game: GameEntry, dvdUri: String?, dvdPath: String?, chihiroDir: File?) {
    // MainActivity runs in :xemu, so the disc selection must be flushed before
    // the other process reads SharedPreferences during startup.
    val launchEditor = prefs.edit()
    PerGameSettingsManager.applyRuntimeOverridesToEditor(
      context = this,
      editor = launchEditor,
      relativePath = game.relativePath,
    )
    if (dvdPath != null) {
      launchEditor.putString("dvdPath", dvdPath).remove("dvdUri")
    } else {
      launchEditor.putString("dvdUri", dvdUri).remove("dvdPath")
    }
    launchEditor
      .putString(HakuxLaunch.PREF_LAST_GAME, game.relativePath)
      .putBoolean("skip_game_picker", false)
      .commit()

    // The game's core (its per-game override, else the global choice). The
    // hakuX core reads its disc from the intent, a local path as a file:// URI.
    val hakuxDisc = HakuxLaunch.discUri(dvdUri, dvdPath)
    val hakux = hakuxDisc != null && HakuxLaunch.selectedCore(this) == HakuxLaunch.CORE_HAKUX

    // Auto-save on exit: where the player left off last time, offered first.
    val hakuxKey = if (chihiroDir != null) HakuxLaunch.CHIHIRO_STATE_KEY + chihiroDir.absolutePath else hakuxDisc
    val auto = when {
      hakux -> hakuxKey?.let { AutoSave.hakux(this, it) }
      else -> AutoSave.xemuDiscKey(dvdUri, dvdPath)?.let { AutoSave.xemu(this, it) }
    }
    if (auto == null) {
      startGameCore(dvdUri, dvdPath, chihiroDir, hakuxDisc, hakux, resume = null)
      return
    }
    val resume = if (hakux) {
      com.izzy2lost.x1box.hakux.HakuxStateStore(this, hakuxKey!!).state(AutoSave.HAKUX_SLOT).absolutePath
    } else {
      AutoSave.XEMU_SNAPSHOT
    }
    showContinueDialog(game.title, auto,
      onContinue = { startGameCore(dvdUri, dvdPath, chihiroDir, hakuxDisc, hakux, resume) },
      onFresh = { startGameCore(dvdUri, dvdPath, chihiroDir, hakuxDisc, hakux, resume = null) },
    )
  }

  /** "Pick up where you left off?" with the auto-save's frame and age (AutoSave). */
  private fun showContinueDialog(title: String, auto: AutoSave.Found, onContinue: () -> Unit, onFresh: () -> Unit) {
    val content = layoutInflater.inflate(R.layout.dialog_continue, null, false)
    val thumb = content.findViewById<ImageView>(R.id.continue_thumbnail)
    val bitmap = auto.thumbnail()
    if (bitmap != null) thumb.setImageBitmap(bitmap) else thumb.visibility = View.GONE
    val ago = android.text.format.DateUtils.getRelativeTimeSpanString(
      auto.savedAt, System.currentTimeMillis(), android.text.format.DateUtils.MINUTE_IN_MILLIS,
    )
    content.findViewById<TextView>(R.id.continue_when).text = getString(R.string.auto_save_saved_ago, ago)
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(title)
      .setView(content)
      .setPositiveButton(R.string.auto_save_continue) { _, _ -> onContinue() }
      .setNegativeButton(R.string.auto_save_start_fresh) { _, _ -> onFresh() }
      .show()
      // a controller's A picks Continue straight away
      .getButton(android.content.DialogInterface.BUTTON_POSITIVE)?.requestFocus()
  }

  /**
   * The game in its core; [resume] is the auto-save to start into (a hakuX state's path,
   * or xemu's snapshot name), null to boot fresh.
   */
  private fun startGameCore(
    dvdUri: String?, dvdPath: String?, chihiroDir: File?, hakuxDisc: String?, hakux: Boolean, resume: String?,
  ) {
    if (hakux && hakuxDisc != null) {
      // One hard disk for both cores: the image's saves go to the hakuX core's
      // folder first (HakuxHddSync), and come back when it returns.
      HakuxHddSync.async({ HakuxHddSync.exportBeforeRun(this) }) { ok ->
        runOnUiThread {
          if (!ok) {
            Toast.makeText(this, R.string.hakux_sync_failed, Toast.LENGTH_LONG).show()
          }
          if (chihiroDir == null) {
            HakuxLaunch.launch(this, hakuxDisc, resume)
          } else if (!HakuxLaunch.launchChihiro(this, chihiroDir, resume)) {
            Toast.makeText(this, getString(R.string.chihiro_unpack_failed, "no .xbe"), Toast.LENGTH_LONG).show()
          }
        }
      }
      return
    }

    // Setup lets a hakuX user skip xemu's boot ROM, flash and hard disk; a game
    // set to xemu sends them back for those first.
    if (!HakuxLaunch.xemuFilesReady(this)) {
      Toast.makeText(this, R.string.xemu_files_required, Toast.LENGTH_LONG).show()
      startActivity(
        Intent(this, SetupWizardActivity::class.java)
          .putExtra(SetupWizardActivity.EXTRA_REQUIRE_XEMU_FILES, true)
      )
      return
    }

    val resumeXemu = resume != null
    // A Chihiro game (its unpacked folder) boots the Chihiro BIOS in xemu.
    if (dvdPath != null && File(dvdPath, "boot.id").isFile) {
      withChihiroFiles { launchXemu(resumeXemu) }
      return
    }
    launchXemu(resumeXemu)
  }

  /** MainActivity (:xemu) on the disc in prefs, a hakuX run's saves back in the image first. */
  private fun launchXemu(resumeAutoSave: Boolean = false) {
    val intent = Intent(this, MainActivity::class.java)
    if (resumeAutoSave) intent.putExtra(MainActivity.EXTRA_AUTO_LOAD_SNAPSHOT_SLOT, AutoSave.XEMU_SLOT)
    if (HakuxHddSync.pending(this)) {
      // a hakuX run's saves go back into the image before xemu opens it
      HakuxHddSync.async({ HakuxHddSync.importAfterRun(this) }) {
        runOnUiThread { EmulationProcessHandoff.launch(this, intent) }
      }
      return
    }
    EmulationProcessHandoff.launch(this, intent)
  }

  /** The library strips the extension from the title, so use the file name. */
  private fun gameFileName(game: GameEntry): String =
    game.relativePath.substringAfterLast('/').ifEmpty { game.title }

  private fun isFatxImageGame(game: GameEntry): Boolean {
    if (!gameFileName(game).lowercase(Locale.ROOT).endsWith(".bin")) return false
    return runCatching {
      contentResolver.openInputStream(game.uri)?.use { ChihiroGameFolder.isFatxImage(it) }
    }.getOrNull() == true
  }

  private fun prepareChihiroGameFolder(game: GameEntry, hakux: Boolean) {
    val dest = if (hakux) ChihiroGameFolder.hakuxGameDir(this, gameFileName(game))
               else ChihiroGameFolder.gameDir(this, gameFileName(game))
    val marker = File(dest, ".unpacked")
    // The hakuX core is told the folder; its disc slot only has to name something.
    fun start() = startGame(game, dvdUri = null, dvdPath = dest.absolutePath, chihiroDir = dest.takeIf { hakux })
    if (marker.isFile && dest.isDirectory) {
      start()
      return
    }

    val dialog = android.app.ProgressDialog(this).apply {
      setMessage(getString(R.string.chihiro_unpacking))
      setCancelable(false)
      show()
    }

    Thread {
      val result = runCatching {
        // Stage the image locally first: RandomAccessFile needs a real file and
        // the source usually lives on removable storage behind SAF.
        dest.deleteRecursively()
        dest.mkdirs()
        val staged = File(dest, ".image.bin")
        contentResolver.openInputStream(game.uri)!!.use { ins ->
          staged.outputStream().buffered().use { os -> ins.copyTo(os) }
        }
        val n = ChihiroGameFolder.extract(staged, dest) { count, name ->
          runOnUiThread {
            dialog.setMessage(getString(R.string.chihiro_unpacking_file, count, name))
          }
        }
        staged.delete()
        marker.writeText("1")
        n
      }
      runOnUiThread {
        dialog.dismiss()
        result.onSuccess { n ->
          Toast.makeText(this, getString(R.string.chihiro_unpacked, n),
                         Toast.LENGTH_SHORT).show()
          start()
        }.onFailure { e ->
          dest.deleteRecursively()
          Toast.makeText(this, getString(R.string.chihiro_unpack_failed,
                                         e.message ?: "unknown error"),
                         Toast.LENGTH_LONG).show()
        }
      }
    }.start()
  }

  private fun scanFolderForGames(folderUri: Uri): List<GameEntry> {
    val root = DocumentFile.fromTreeUri(this, folderUri) ?: return emptyList()
    val stack = ArrayDeque<Pair<DocumentFile, String>>()
    stack.add(root to "")

    val games = ArrayList<GameEntry>()
    val seenDiscFormatKeys = HashSet<String>()
    val seenXbeKeys = HashSet<String>()
    while (stack.isNotEmpty()) {
      val (node, prefix) = stack.removeLast()
      val files = try {
        node.listFiles()
      } catch (_: Exception) {
        emptyArray()
      }
      for (child in files) {
        val name = child.name ?: continue
        if (child.isDirectory) {
          stack.add(child to (prefix + name + "/"))
          continue
        }
        if (!child.isFile || !isSupportedGame(name)) {
          continue
        }
        /* A split image is listed once, by its first part, with every part's size */
        if (DiscParts.isLaterPart(name)) {
          continue
        }
        val laterParts = if (DiscParts.splitIndex(name) == 1) {
          val byName = files.associateBy { it.name?.lowercase(Locale.ROOT) }
          DiscParts.laterPartNames(name).map { byName[it.lowercase(Locale.ROOT)] }
            .takeWhile { it != null }.filterNotNull()
        } else {
          emptyList()
        }
        val sizeBytes = child.length() + laterParts.sumOf { it.length() }
        val discImageFormat = if (laterParts.isNotEmpty()) {
          DiscImageFormat.SPLIT
        } else {
          resolveDiscImageFormat(child.uri, name, sizeBytes, seenDiscFormatKeys)
        }
        val xbe = if (discImageFormat == DiscImageFormat.XISO ||
          discImageFormat == DiscImageFormat.REGULAR_ISO ||
          discImageFormat == DiscImageFormat.CHD ||
          discImageFormat == DiscImageFormat.COMPRESSED ||
          discImageFormat == DiscImageFormat.SPLIT
        ) {
          xbeMetadataCache.get(child.uri, sizeBytes, seenXbeKeys)
        } else {
          null
        }
        games.add(
          GameEntry(
            title = chihiroImageTitle(child.uri, name, sizeBytes) ?: toGameTitle(name),
            uri = child.uri,
            relativePath = prefix + name,
            sizeBytes = sizeBytes,
            discImageFormat = discImageFormat,
            xbeTitle = xbe?.titleName?.ifBlank { null },
            xbeIcon = xbe?.icon,
            titleId = xbe?.titleId ?: 0,
          )
        )
      }
    }

    games.sortBy { it.title.lowercase(Locale.ROOT) }
    persistDiscFormatCache(seenDiscFormatKeys)
    xbeMetadataCache.persist(seenXbeKeys)
    return games
  }

  private fun discFormatCacheFile(): File = File(filesDir, "disc_format_cache.tsv")

  private fun loadDiscFormatCacheIfNeeded() {
    if (discFormatCacheLoaded) {
      return
    }
    synchronized(discFormatCacheLock) {
      if (discFormatCacheLoaded) {
        return
      }
      val cacheFile = discFormatCacheFile()
      if (cacheFile.isFile) {
        runCatching {
          cacheFile.forEachLine(Charsets.UTF_8) { line ->
            val split = line.lastIndexOf('\t')
            if (split <= 0 || split >= line.lastIndex) {
              return@forEachLine
            }
            val key = line.substring(0, split)
            val formatName = line.substring(split + 1)
            runCatching { DiscImageFormat.valueOf(formatName) }
              .getOrNull()
              ?.let { format -> discFormatCache[key] = format }
          }
        }
      }
      discFormatCacheLoaded = true
    }
  }

  private fun persistDiscFormatCache(seenKeys: Set<String>) {
    synchronized(discFormatCacheLock) {
      if (!discFormatCacheLoaded) {
        return
      }

      var changed = discFormatCacheDirty
      val iterator = discFormatCache.keys.iterator()
      while (iterator.hasNext()) {
        if (iterator.next() !in seenKeys) {
          iterator.remove()
          changed = true
        }
      }

      if (!changed) {
        return
      }

      val cacheFile = discFormatCacheFile()
      if (discFormatCache.isEmpty()) {
        cacheFile.delete()
        discFormatCacheDirty = false
        return
      }

      runCatching {
        cacheFile.parentFile?.mkdirs()
        cacheFile.bufferedWriter(Charsets.UTF_8).use { writer ->
          discFormatCache.entries.forEach { (key, format) ->
            writer.append(key)
            writer.append('\t')
            writer.append(format.name)
            writer.append('\n')
          }
        }
        discFormatCacheDirty = false
      }
    }
  }

  private fun discFormatCacheKey(uri: Uri, sizeBytes: Long): String =
    uri.toString() + "\t" + sizeBytes

  /*
   * A Chihiro netboot image is named for the board -- "CT3.bin", "ghostsqu"
   * -- but the game's own name is inside it, in boot.id. Prefer that over
   * the filename, so the label and the cover match whatever the dump is
   * called.
   */
  private fun chihiroImageTitle(uri: Uri, fileName: String, sizeBytes: Long): String? {
    if (!fileName.endsWith(".bin", ignoreCase = true)) {
      return null
    }
    val key = "$uri|$sizeBytes"
    chihiroTitleCache[key]?.let { return it.ifEmpty { null } }
    val title = ChihiroGameFolder.readTitle(this, uri)
    chihiroTitleCache[key] = title.orEmpty()
    return title
  }

  private fun resolveDiscImageFormat(
    uri: Uri,
    fileName: String,
    sizeBytes: Long,
    seenKeys: MutableSet<String>,
  ): DiscImageFormat {
    val lower = fileName.lowercase(Locale.ROOT)
    if (ChdNative.isChdName(lower)) {
      return DiscImageFormat.CHD
    }
    if (lower.endsWith(".cci") || lower.endsWith(".cso") || lower.endsWith(".zso")) {
      return DiscImageFormat.COMPRESSED
    }
    if (!isDiscImageFormatDetectable(lower)) {
      return DiscImageFormat.OTHER
    }

    val cacheKey = discFormatCacheKey(uri, sizeBytes)
    seenKeys.add(cacheKey)

    synchronized(discFormatCacheLock) {
      discFormatCache[cacheKey]?.let { cached ->
        return cached
      }
    }

    val detected = detectDiscImageFormat(uri, fileName)
    synchronized(discFormatCacheLock) {
      if (discFormatCache[cacheKey] != detected) {
        discFormatCache[cacheKey] = detected
        discFormatCacheDirty = true
      }
    }
    return detected
  }

  private fun detectDiscImageFormat(uri: Uri, fileName: String): DiscImageFormat {
    val lower = fileName.lowercase(Locale.ROOT)
    if (!isDiscImageFormatDetectable(lower)) {
      return DiscImageFormat.OTHER
    }

    return try {
      contentResolver.openFileDescriptor(uri, "r")?.use { descriptor ->
        readDiscImageFormat(descriptor)
      } ?: DiscImageFormat.UNKNOWN_ISO
    } catch (_: Exception) {
      DiscImageFormat.UNKNOWN_ISO
    }
  }

  private fun isDiscImageFormatDetectable(lowerFileName: String): Boolean {
    return lowerFileName.endsWith(".iso") || lowerFileName.endsWith(".xiso")
  }

  private fun readDiscImageFormat(descriptor: ParcelFileDescriptor): DiscImageFormat {
    FileInputStream(descriptor.fileDescriptor).use { input ->
      val channel = input.channel
      val imageSize = channel.size()
      val header = ByteBuffer.allocate(XDVDFS_VOLUME_DESCRIPTOR_SIZE.toInt())

      for (offset in XDVDFS_IMAGE_OFFSETS) {
        val descriptorOffset = offset + XDVDFS_VOLUME_DESCRIPTOR_OFFSET
        if (imageSize < descriptorOffset + XDVDFS_VOLUME_DESCRIPTOR_SIZE) {
          continue
        }

        header.clear()
        channel.position(descriptorOffset)

        while (header.hasRemaining()) {
          val read = channel.read(header)
          if (read <= 0) {
            break
          }
        }

        if (header.hasRemaining()) {
          continue
        }

        if (isValidXdvdfsVolumeDescriptor(header.array())) {
          return if (offset == 0L) DiscImageFormat.XISO else DiscImageFormat.REGULAR_ISO
        }
      }
    }

    return DiscImageFormat.UNKNOWN_ISO
  }

  private fun isValidXdvdfsVolumeDescriptor(header: ByteArray): Boolean {
    return matchesXdvdfsMagic(header, 0) &&
      matchesXdvdfsMagic(header, XDVDFS_TRAILING_MAGIC_OFFSET)
  }

  private fun matchesXdvdfsMagic(buffer: ByteArray, startIndex: Int): Boolean {
    if (buffer.size < startIndex + XDVDFS_VOLUME_MAGIC.size) {
      return false
    }

    for (index in XDVDFS_VOLUME_MAGIC.indices) {
      if (buffer[startIndex + index] != XDVDFS_VOLUME_MAGIC[index]) {
        return false
      }
    }

    return true
  }

  private fun isSupportedGame(name: String): Boolean {
    val lower = name.lowercase(Locale.ROOT)
    if (lower.endsWith(".xiso.iso")) {
      return true
    }
    val ext = lower.substringAfterLast('.', "")
    return ext.isNotEmpty() && gameExts.contains(ext)
  }

  private fun toGameTitle(name: String): String {
    val fileName = DiscParts.withoutPartNumber(name)
    val lower = fileName.lowercase(Locale.ROOT)
    val rawTitle = when {
      lower.endsWith(".xiso.iso") -> fileName.dropLast(".xiso.iso".length)
      lower.endsWith(".xiso.chd") -> fileName.dropLast(".xiso.chd".length)
      fileName.contains('.') -> fileName.substringBeforeLast('.')
      else -> fileName
    }
    val cleanedTitle = rawTitle
      .replace(Regex("(\\s*(\\([^\\)]*\\)|\\[[^\\]]*\\]))+$"), "")
      .replace(Regex("\\s+"), " ")
      .trim()
    return cleanedTitle.ifEmpty { rawTitle.trim() }
  }

  private fun formatSize(bytes: Long): String {
    if (bytes <= 0L) {
      return "Unknown"
    }
    val units = arrayOf("B", "KB", "MB", "GB", "TB")
    var value = bytes.toDouble()
    var unitIndex = 0
    while (value >= 1024.0 && unitIndex < units.lastIndex) {
      value /= 1024.0
      unitIndex++
    }
    return String.format(Locale.US, "%.1f %s", value, units[unitIndex])
  }

  private fun isFolderReady(uri: Uri?): Boolean {
    if (uri == null || !hasPersistedReadPermission(uri)) {
      return false
    }
    val root = DocumentFile.fromTreeUri(this, uri) ?: return false
    return root.exists() && root.isDirectory
  }

  private fun persistUriPermission(uri: Uri) {
    val flags = Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION
    try {
      contentResolver.takePersistableUriPermission(uri, flags)
    } catch (_: SecurityException) {
    }
  }

  private fun hasPersistedReadPermission(uri: Uri): Boolean {
    return contentResolver.persistedUriPermissions.any { perm ->
      perm.uri == uri && perm.isReadPermission
    }
  }

  private fun hasPersistedWritePermission(uri: Uri): Boolean {
    return contentResolver.persistedUriPermissions.any { perm ->
      perm.uri == uri && perm.isWritePermission
    }
  }

  private fun dp(value: Int): Int {
    return (value * resources.displayMetrics.density).toInt()
  }

  private fun showAboutDialog() {
    val links = listOf(
      getString(R.string.library_about_link_source) to getString(R.string.library_about_url_source),
      getString(R.string.library_about_link_privacy) to getString(R.string.library_about_url_privacy),
      getString(R.string.library_about_link_fork) to getString(R.string.library_about_url_fork),
      getString(R.string.library_about_link_license) to getString(R.string.library_about_url_license),
      getString(R.string.library_about_link_disclaimer) to getString(R.string.library_about_url_disclaimer)
    )

    val message = SpannableStringBuilder().apply {
      append(getString(R.string.library_about_message))
      append("\n\n")
      links.forEachIndexed { index, pair ->
        val label = pair.first
        val url = pair.second
        append(label)
        append('\n')
        val start = length
        append(url)
        setSpan(
          object : ClickableSpan() {
            override fun onClick(widget: View) {
              openExternalLink(url)
            }
          },
          start,
          length,
          Spanned.SPAN_EXCLUSIVE_EXCLUSIVE
        )
        if (index != links.lastIndex) {
          append("\n\n")
        }
      }
    }

    val dialog = MaterialAlertDialogBuilder(this)
      .setTitle(R.string.library_about_title)
      .setMessage(message)
      .setPositiveButton(android.R.string.ok, null)
      .show()

    dialog.findViewById<TextView>(android.R.id.message)?.apply {
      movementMethod = LinkMovementMethod.getInstance()
      linksClickable = true
    }
  }

  private fun customCoversDir(): File = File(filesDir, "custom_covers")

  private fun getCustomCoverFile(game: GameEntry): File =
    File(customCoversDir(), "${collapseCoverKey(game.title)}.png")

  private fun saveCustomCover(game: GameEntry, uri: Uri) {
    val dir = customCoversDir()
    if (!dir.exists()) dir.mkdirs()
    val target = getCustomCoverFile(game)
    try {
      val input = contentResolver.openInputStream(uri) ?: run {
        Toast.makeText(this, getString(R.string.library_custom_cover_failed), Toast.LENGTH_SHORT).show()
        return
      }
      input.use { stream ->
        FileOutputStream(target).use { output ->
          stream.copyTo(output)
        }
      }
      boxArtCache.remove(normalizeCoverKey(game.title))
      renderGames()
      Toast.makeText(this, getString(R.string.library_custom_cover_set), Toast.LENGTH_SHORT).show()
    } catch (_: IOException) {
      Toast.makeText(this, getString(R.string.library_custom_cover_failed), Toast.LENGTH_SHORT).show()
    }
  }

  private fun removeCustomCover(game: GameEntry) {
    val file = getCustomCoverFile(game)
    if (file.exists()) {
      file.delete()
      boxArtCache.remove(normalizeCoverKey(game.title))
      renderGames()
      Toast.makeText(this, getString(R.string.library_custom_cover_removed), Toast.LENGTH_SHORT).show()
    }
  }

  private fun confirmDeleteGame(game: GameEntry) {
    val folderUri = gamesFolderUri
    if (folderUri == null) {
      Toast.makeText(this, getString(R.string.library_no_folder), Toast.LENGTH_SHORT).show()
      return
    }
    if (!hasPersistedWritePermission(folderUri)) {
      Toast.makeText(
        this,
        getString(R.string.library_delete_write_permission),
        Toast.LENGTH_LONG
      ).show()
      pickGamesFolder.launch(folderUri)
      return
    }

    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.library_delete_title)
      .setMessage(getString(R.string.library_delete_confirm_message, game.title))
      .setPositiveButton(R.string.library_delete_action) { _, _ ->
        deleteGame(game)
      }
      .setNegativeButton(android.R.string.cancel, null)
      .show()
  }

  private fun deleteGame(game: GameEntry) {
    if (isConvertingIso) {
      Toast.makeText(this, getString(R.string.library_convert_busy), Toast.LENGTH_SHORT).show()
      return
    }

    val folderUri = gamesFolderUri
    if (folderUri == null) {
      Toast.makeText(this, getString(R.string.library_no_folder), Toast.LENGTH_SHORT).show()
      return
    }

    val root = DocumentFile.fromTreeUri(this, folderUri)
    val parent = root?.let { resolveParentDirectory(it, game.relativePath) }
    val sourceName = game.relativePath.substringAfterLast('/')
    val target = parent?.findFile(sourceName)

    if (target == null || !target.isFile) {
      Toast.makeText(this, getString(R.string.library_delete_failed, game.title), Toast.LENGTH_LONG).show()
      loadGames()
      return
    }

    val deleted = runCatching { target.delete() }.getOrDefault(false)
    if (!deleted) {
      Toast.makeText(this, getString(R.string.library_delete_failed, game.title), Toast.LENGTH_LONG).show()
      return
    }

    val customCover = getCustomCoverFile(game)
    if (customCover.exists()) {
      customCover.delete()
    }
    PerGameSettingsManager.clearOverrides(this, game.relativePath)
    boxArtCache.remove(normalizeCoverKey(game.title))
    boxArtMisses.remove(normalizeCoverKey(game.title))

    Toast.makeText(this, getString(R.string.library_delete_success, game.title), Toast.LENGTH_SHORT).show()
    loadGames()
  }

  private fun showGameContextMenu(game: GameEntry) {
    val actions = buildList {
      add(GameContextAction.PER_GAME_SETTINGS)
      add(GameContextAction.CHANGE_COVER)
      if (canCompressToChd(game)) {
        add(GameContextAction.COMPRESS_CHD)
      }
      add(GameContextAction.DELETE_GAME)
    }
    val options = actions.map { action ->
      when (action) {
        GameContextAction.PER_GAME_SETTINGS -> getString(R.string.library_per_game_settings_option)
        GameContextAction.CHANGE_COVER -> getString(R.string.library_change_cover)
        GameContextAction.COMPRESS_CHD -> getString(R.string.library_chd_option)
        GameContextAction.DELETE_GAME -> getString(R.string.library_delete_option)
      }
    }.toTypedArray()

    val dp = resources.displayMetrics.density
    lateinit var contextDialog: androidx.appcompat.app.AlertDialog

    val buttonList = LinearLayout(this).apply {
      orientation = LinearLayout.VERTICAL
      setPadding((20 * dp).toInt(), (12 * dp).toInt(), (20 * dp).toInt(), 0)
      options.forEachIndexed { i, label ->
        addView(MaterialButton(this@GameLibraryActivity, null,
          com.google.android.material.R.attr.materialButtonOutlinedStyle).apply {
          text = label
          layoutParams = LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.MATCH_PARENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
          ).also { lp -> lp.bottomMargin = (8 * dp).toInt() }
          setOnClickListener {
            contextDialog.dismiss()
            when (actions[i]) {
              GameContextAction.PER_GAME_SETTINGS -> {
                startActivity(
                  Intent(this@GameLibraryActivity, PerGameSettingsActivity::class.java)
                    .putExtra(PerGameSettingsActivity.EXTRA_GAME_TITLE, game.title)
                    .putExtra(PerGameSettingsActivity.EXTRA_GAME_RELATIVE_PATH, game.relativePath)
                )
              }
              GameContextAction.CHANGE_COVER -> showCoverOptions(game)
              GameContextAction.COMPRESS_CHD -> confirmChdConversion(game)
              GameContextAction.DELETE_GAME -> confirmDeleteGame(game)
            }
          }
        })
      }
    }

    contextDialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(game.title)
      .setView(buttonList)
      .setNegativeButton(android.R.string.cancel, null)
      .create()
    contextDialog.show()
  }

  private fun openExternalLink(url: String) {
    val intent = Intent(Intent.ACTION_VIEW, Uri.parse(url)).apply {
      addCategory(Intent.CATEGORY_BROWSABLE)
    }
    try {
      startActivity(intent)
    } catch (_: Exception) {
      Toast.makeText(this, getString(R.string.library_about_open_failed), Toast.LENGTH_SHORT).show()
    }
  }
}
