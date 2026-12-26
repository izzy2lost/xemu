package com.izzy2lost.x1box

import android.annotation.SuppressLint
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.Color
import android.graphics.Typeface
import android.hardware.input.InputManager
import android.net.Uri
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.Process
import android.os.SystemClock
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.ViewConfiguration
import android.window.OnBackInvokedCallback
import android.window.OnBackInvokedDispatcher
import android.widget.BaseAdapter
import android.widget.FrameLayout
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ListView
import android.widget.RelativeLayout
import android.widget.TextView
import android.widget.Toast
import androidx.core.content.ContextCompat
import androidx.core.widget.NestedScrollView
import com.google.android.material.button.MaterialButton
import androidx.appcompat.app.AlertDialog
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import org.libsdl.app.SDLActivity
import org.libsdl.app.SDLControllerManager
import org.libsdl.app.SDLSurface
import java.io.File
import kotlin.math.max
import kotlin.math.roundToInt

class MainActivity : SDLActivity(), InputManager.InputDeviceListener {
  companion object {
    const val EXTRA_AUTO_LOAD_SNAPSHOT_SLOT = "com.izzy2lost.x1box.extra.AUTO_LOAD_SNAPSHOT_SLOT"
    private const val TOTAL_SNAPSHOT_SLOTS = 10
    private const val TAG = "MainActivity"
    private const val EXIT_WATCHDOG_MS = 8000L
    private const val AUTO_SAVE_MIN_SESSION_MS = 15_000L
    private const val HOTKEY_EXIT_CONFIRM_MS = 2000L
    /* xemu has no speed control, so no fast forward */
    private val XEMU_HOTKEYS = ControllerHotkeys.Action.entries - ControllerHotkeys.Action.FAST_FORWARD
    private const val LAN_EVENT_POLL_MS = 1000L
  }

  private enum class PendingCloseAction {
    NONE,
    RETURN_TO_LIBRARY,
    QUIT_APP,
  }

  private data class SnapshotSlotPreview(
    val slot: Int,
    val slotLabel: String,
    val gameTitle: String,
    val thumbnail: Bitmap?,
  )

  private var onScreenController: OnScreenController? = null
  private var controllerBridge: ControllerInputBridge? = null
  private lateinit var controllerSettings: ControllerSettings
  private var touchLayoutToolbar: View? = null
  private var isControllerVisible = false
  private var inputManager: InputManager? = null
  private var hasPhysicalController = false
  private var inGameMenuDialog: AlertDialog? = null
  private var startButtonDown = false
  private var selectButtonDown = false
  private var comboTriggered = false
  private val hotkeys by lazy { ControllerHotkeys.Matcher(ControllerHotkeys.load(this), ::runHotkey) }
  private var hotkeySnapshotBusy = false
  private var exitHotkeyArmedAt = 0L
  private var suspendedByLifecycle = false
  private var resumeEmulationOnMenuDismiss = false
  private var startupSnapshotSlot: Int? = null
  private var startupSnapshotLoadScheduled = false
  private var pendingCloseAction = PendingCloseAction.NONE
  private lateinit var swipeUpGestureRecognizer: SwipeUpGestureRecognizer
  private var fpsTextView: TextView? = null
  private val fpsHandler = Handler(Looper.getMainLooper())
  private val fpsUpdateInterval = 1000L
  private val fpsRunnable = object : Runnable {
    override fun run() {
      fpsTextView?.text = "FPS: ${nativeGetFps()}"
      fpsHandler.postDelayed(this, fpsUpdateInterval)
    }
  }
  private var lanMulticastLock: WifiManager.MulticastLock? = null
  private var lanHostAddress = ""
  private val lanEventRunnable = object : Runnable {
    override fun run() {
      while (true) {
        val packed = nativePollLanEvent()
        if (packed == 0L) break
        SystemLink.eventMessage(this@MainActivity, (packed ushr 32).toInt(), packed.toInt(), lanHostAddress)
          ?.let { Toast.makeText(this@MainActivity, it, Toast.LENGTH_LONG).show() }
      }
      fpsHandler.postDelayed(this, LAN_EVENT_POLL_MS)
    }
  }

  override fun loadLibraries() {
    super.loadLibraries()
    initializeGpuDriver()
  }

  private fun initializeGpuDriver() {
    GpuDriverHelper.init(this)
    if (!GpuDriverHelper.supportsCustomDriverLoading()) {
      android.util.Log.i(TAG, "GPU driver: custom loading not supported on this device")
      return
    }
    val override = PerGameSettingsManager.getRuntimeOverride(this, "setting_gpu_driver")
    when {
      override == null -> {
        // No per-game override — global behavior
        val driverLib = GpuDriverHelper.getInstalledDriverLibrary()
        if (driverLib != null) {
          android.util.Log.i(TAG, "GPU driver: loading custom driver=$driverLib")
          GpuDriverHelper.initializeDriver(driverLib)
        } else {
          android.util.Log.i(TAG, "GPU driver: no custom driver installed, initializing system driver via adrenotools")
          GpuDriverHelper.initializeDriver()
        }
      }
      override == "system" -> {
        android.util.Log.i(TAG, "GPU driver: per-game override → system driver")
        GpuDriverHelper.initializeDriver()
      }
      else -> {
        // ZIP basename of a specific driver in storage dir
        val zipFile = java.io.File(GpuDriverHelper.driverStorageDir, override)
        if (zipFile.exists() && GpuDriverHelper.installDriver(zipFile)) {
          val libName = GpuDriverHelper.getInstalledDriverLibrary()
          android.util.Log.i(TAG, "GPU driver: per-game override → $override (lib=$libName)")
          GpuDriverHelper.initializeDriver(libName)
        } else {
          android.util.Log.w(TAG, "GPU driver: per-game $override not found or install failed, falling back to system")
          GpuDriverHelper.initializeDriver()
        }
      }
    }
  }

  override fun createSDLSurface(context: Context): SDLSurface {
    return super.createSDLSurface(context).apply {
      layoutParams = RelativeLayout.LayoutParams(
        ViewGroup.LayoutParams.MATCH_PARENT,
        ViewGroup.LayoutParams.MATCH_PARENT
      )
      keepScreenOn = true
    }
  }

  /**
   * Called from native code (xemu_android.cpp): a split image's parts after uri's, one URI
   * a line; empty for anything else.
   */
  @androidx.annotation.Keep
  fun discLaterPartUris(uri: String): String =
    runCatching { DiscParts.laterParts(this, Uri.parse(uri)).joinToString("\n") }.getOrDefault("")

  override fun onCreate(savedInstanceState: Bundle?) {
    super.onCreate(savedInstanceState)
    DebugLog.initialize(this)
    OrientationLocker(this, landscapeOnly = true).enable()
    window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    val requestedSlot = intent?.getIntExtra(EXTRA_AUTO_LOAD_SNAPSHOT_SLOT, 0) ?: 0
    if (requestedSlot in 1..TOTAL_SNAPSHOT_SLOTS || requestedSlot == AutoSave.XEMU_SLOT) {
      startupSnapshotSlot = requestedSlot
    }
    initializeSwipeMenuGesture()
    setupOnScreenController()
    setupFpsOverlay()
    setupSystemLink()
    setupControllerDetection()
    hideSystemUI()
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
      registerPredictiveBackCallback()
    }
  }

  override fun onWindowFocusChanged(hasFocus: Boolean) {
    super.onWindowFocusChanged(hasFocus)
    if (hasFocus) {
      hideSystemUI()
      updateFpsOverlayPosition()
    } else {
      // Release all on-screen inputs when the window loses focus (e.g. a system
      // gesture panel, notification shade, or dialog appears). Without this,
      // triggers can stay "pressed" if the touch UP event is never delivered.
      onScreenController?.resetAllInputs()
      controllerBridge?.reset()
      hotkeys.reset()
    }
  }

  @SuppressLint("GestureBackNavigation")
  override fun onBackPressed() {
    handleBackNavigation()
  }

  private fun handleBackNavigation() {
    if (isEditingTouchLayout()) {
      finishTouchLayoutEditor()
      return
    }
    val currentDialog = inGameMenuDialog
    if (currentDialog?.isShowing == true) {
      currentDialog.dismiss()
      return
    }
    showInGameMenu()
  }

  @androidx.annotation.RequiresApi(Build.VERSION_CODES.TIRAMISU)
  private fun registerPredictiveBackCallback() {
    onBackInvokedDispatcher.registerOnBackInvokedCallback(
      OnBackInvokedDispatcher.PRIORITY_DEFAULT,
      OnBackInvokedCallback(::handleBackNavigation),
    )
  }

  override fun dispatchKeyEvent(event: KeyEvent): Boolean {
    if (event.keyCode == KeyEvent.KEYCODE_F12) {
      if (event.action == KeyEvent.ACTION_DOWN && event.repeatCount == 0) {
        nativeDumpDiagFrames(1)
        controllerBridge?.onButtonPressed(OnScreenController.Button.A)
        Handler(Looper.getMainLooper()).postDelayed({
          controllerBridge?.onButtonReleased(OnScreenController.Button.A)
        }, 100L)
      }
      return true
    }

    if (event.keyCode == KeyEvent.KEYCODE_BACK && !isGamepadKeyEvent(event)) {
      if (event.action == KeyEvent.ACTION_UP && event.repeatCount == 0) {
        val currentDialog = inGameMenuDialog
        if (isEditingTouchLayout()) {
          finishTouchLayoutEditor()
        } else if (currentDialog?.isShowing == true) {
          currentDialog.dismiss()
        } else {
          showInGameMenu()
        }
      }
      return true
    }

    if (isGamepadKeyEvent(event) && !isEditingTouchLayout() && hotkeys.onKey(event)) {
      return true
    }
    if (handleGamepadMenuCombo(event)) {
      return true
    }
    return super.dispatchKeyEvent(event)
  }

  override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
    hotkeys.onMotion(event)
    return super.dispatchGenericMotionEvent(event)
  }

  private fun runHotkey(action: ControllerHotkeys.Action) {
    if (pendingCloseAction != PendingCloseAction.NONE) {
      return
    }
    when (action) {
      ControllerHotkeys.Action.MENU -> showInGameMenu()
      ControllerHotkeys.Action.SAVE_STATE, ControllerHotkeys.Action.LOAD_STATE -> {
        if (hotkeySnapshotBusy) {
          return
        }
        // Same route as the menu's slot list: paused, then resumed once done.
        hotkeySnapshotBusy = true
        nativePauseEmulation()
        runSnapshotOperation(ControllerHotkeys.slot(this), action == ControllerHotkeys.Action.SAVE_STATE) {
          hotkeySnapshotBusy = false
        }
      }
      ControllerHotkeys.Action.NEXT_SLOT, ControllerHotkeys.Action.PREVIOUS_SLOT -> {
        val slot = ControllerHotkeys.stepSlot(this, if (action == ControllerHotkeys.Action.NEXT_SLOT) 1 else -1)
        Toast.makeText(this, getString(R.string.hotkey_slot_selected, slot), Toast.LENGTH_SHORT).show()
      }
      ControllerHotkeys.Action.EXIT_GAME -> {
        // Twice within the window, so a stray press doesn't end the session.
        val now = SystemClock.uptimeMillis()
        if (now - exitHotkeyArmedAt <= HOTKEY_EXIT_CONFIRM_MS) {
          exitToGameLibrary()
        } else {
          exitHotkeyArmedAt = now
          Toast.makeText(this, R.string.hotkey_exit_confirm, Toast.LENGTH_SHORT).show()
        }
      }
      ControllerHotkeys.Action.FAST_FORWARD -> {}
    }
  }

  override fun dispatchTouchEvent(event: MotionEvent): Boolean {
    if (shouldHandleActivitySwipeMenu() && swipeUpGestureRecognizer.onTouchEvent(event)) {
      return true
    }
    if (!shouldHandleActivitySwipeMenu()) {
      swipeUpGestureRecognizer.reset()
    }
    return super.dispatchTouchEvent(event)
  }

  private fun hideSystemUI() {
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
      // Android 11 (API 30) and above
      @Suppress("DEPRECATION")
      window.setDecorFitsSystemWindows(false)
      window.insetsController?.let { controller ->
        controller.hide(WindowInsets.Type.systemBars())
        controller.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
      }
    } else {
      // Android 10 and below
      @Suppress("DEPRECATION")
      window.decorView.systemUiVisibility = (
        View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
        or View.SYSTEM_UI_FLAG_FULLSCREEN
        or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
        or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
        or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
        or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
      )
    }
  }

  private fun initializeSwipeMenuGesture() {
    val swipeTouchSlop = ViewConfiguration.get(this).scaledTouchSlop.toFloat()
    swipeUpGestureRecognizer = SwipeUpGestureRecognizer(
      minDistancePx = {
        max(currentGestureHostHeight() * 0.14f, swipeTouchSlop * 8f)
      },
      touchSlopPx = { swipeTouchSlop },
      canStartAt = { _, y ->
        y >= currentGestureHostHeight() * 0.35f
      },
      onTriggered = {
        onScreenController?.resetAllInputs()
        showInGameMenu()
      },
    )
  }

  private fun setupOnScreenController() {
    controllerSettings = ControllerSettings(this)
    // Create on-screen controller
    onScreenController = OnScreenController(this).apply {
      layoutParams = FrameLayout.LayoutParams(
        FrameLayout.LayoutParams.MATCH_PARENT,
        FrameLayout.LayoutParams.MATCH_PARENT
      )
      alpha = controllerSettings.controllerOpacity
      setLayout(controllerSettings.touchLayout)
      onLayoutEdited = { controllerSettings.touchLayout = it }
    }
    applyControllerRemap(ControllerRemap.load(this))

    // Create input bridge
    controllerBridge = ControllerInputBridge()
    // Wrap the bridge so touches that miss a control reach the light gun; the
    // overlay consumes every touch, so SDL never sees a pointer of its own.
    val bridge = controllerBridge!!
    onScreenController?.setControllerListener(
      object : OnScreenController.ControllerListener by bridge {
        override fun onPointerMoved(x: Float, y: Float, down: Boolean) {
          runCatching { nativeSetLightGun(x, y, down) }
        }
      }
    )
    onScreenController?.onMenuButtonTapped = { showInGameMenu() }

    // Add to layout
    mLayout?.addView(onScreenController)

    // Check for existing controllers and show/hide accordingly
    updateControllerVisibility()
  }

  private fun setupSystemLink() {
    val prefs = getSharedPreferences("x1box_prefs", MODE_PRIVATE)
    val mode = prefs.getString(SystemLink.PREF_MODE, SystemLink.MODE_OFF)
    if (mode != SystemLink.MODE_HOST && mode != SystemLink.MODE_JOIN && mode != SystemLink.MODE_AUTO &&
      mode != SystemLink.MODE_KAI) return
    lanHostAddress = prefs.getString(
      if (mode == SystemLink.MODE_KAI) SystemLink.PREF_KAI_HOST else SystemLink.PREF_HOST, "",
    ).orEmpty()
    if (mode == SystemLink.MODE_HOST || mode == SystemLink.MODE_AUTO) {
      // Wi-Fi drivers may filter broadcast frames to save power, and the
      // "Find" probes from joining devices are broadcasts (Auto may host).
      val wifi = applicationContext.getSystemService(WIFI_SERVICE) as? WifiManager
      lanMulticastLock = wifi?.createMulticastLock("x1box-system-link")?.apply {
        setReferenceCounted(false)
        runCatching { acquire() }
      }
    }
    fpsHandler.postDelayed(lanEventRunnable, LAN_EVENT_POLL_MS)
  }

  private fun setupFpsOverlay() {
    fpsTextView = TextView(this).apply {
      text = "FPS: --"
      setTextColor(ContextCompat.getColor(this@MainActivity, R.color.xemu_green))
      setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
      typeface = Typeface.MONOSPACE
      setShadowLayer(2f, 1f, 1f, Color.BLACK)
      setPadding(16, 8, 16, 8)
      setBackgroundColor(Color.argb(100, 0, 0, 0))
      maxLines = 1
      visibility = View.GONE
    }
    val params = RelativeLayout.LayoutParams(
      RelativeLayout.LayoutParams.WRAP_CONTENT,
      RelativeLayout.LayoutParams.WRAP_CONTENT
    ).apply {
      addRule(RelativeLayout.ALIGN_PARENT_TOP)
      addRule(RelativeLayout.ALIGN_PARENT_START)
    }
    mLayout?.addView(fpsTextView, params)
    updateFpsOverlayPosition()
  }

  private fun updateFpsOverlayPosition() {
    val hostLayout = mLayout ?: return
    val fpsView = fpsTextView ?: return

    fpsView.post {
      val hostWidth = hostLayout.width.toFloat()
      if (hostWidth <= 0f) {
        return@post
      }

      // Match the LT button geometry from OnScreenController so the overlay
      // stays tucked just to its right even as the screen size changes.
      val shoulderButtonRadius = hostWidth * 0.034f
      val shoulderEdgeMargin = shoulderButtonRadius + hostWidth * 0.02f
      val leftTriggerRightEdge = shoulderEdgeMargin + shoulderButtonRadius
      val triggerTopEdge = shoulderEdgeMargin - shoulderButtonRadius
      val gapPx = TypedValue.applyDimension(
        TypedValue.COMPLEX_UNIT_DIP,
        10f,
        resources.displayMetrics
      ).roundToInt()

      val params = fpsView.layoutParams as? RelativeLayout.LayoutParams ?: return@post
      params.leftMargin = leftTriggerRightEdge.roundToInt() + gapPx
      params.topMargin = triggerTopEdge.roundToInt()
      fpsView.layoutParams = params
    }
  }

  override fun onResume() {
    super.onResume()
    if (suspendedByLifecycle) {
      nativeResumeEmulation()
      suspendedByLifecycle = false
    }
    OrientationLocker(this, landscapeOnly = true).enable()
    window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    mLayout?.keepScreenOn = true
    
    // Register virtual controller after SDL is initialized
    // Use a delay to ensure SDL is fully ready
    mLayout?.postDelayed({
      registerVirtualController()
    }, 1000)

    val showFps = getSharedPreferences("x1box_prefs", MODE_PRIVATE)
      .getBoolean("show_fps", false)
    fpsTextView?.visibility = if (showFps) View.VISIBLE else View.GONE
    fpsHandler.removeCallbacks(fpsRunnable)
    if (showFps) {
      fpsHandler.postDelayed(fpsRunnable, fpsUpdateInterval)
    }

    updateFpsOverlayPosition()
    scheduleStartupSnapshotLoadIfRequested()
  }

  override fun onPause() {
    fpsHandler.removeCallbacks(fpsRunnable)
    swipeUpGestureRecognizer.reset()
    onScreenController?.resetAllInputs()
    controllerBridge?.reset()
    resumeEmulationOnMenuDismiss = false
    suspendedByLifecycle = true
    nativePauseEmulation()
    super.onPause()
  }

  private fun resumeEmulationIfSafe() {
    val destroyed =
      Build.VERSION.SDK_INT >= Build.VERSION_CODES.JELLY_BEAN_MR1 && isDestroyed
    if (!suspendedByLifecycle && !isFinishing && !destroyed) {
      nativeResumeEmulation()
    }
  }

  private fun scheduleStartupSnapshotLoadIfRequested() {
    val slot = startupSnapshotSlot ?: return
    if (startupSnapshotLoadScheduled) {
      return
    }
    startupSnapshotLoadScheduled = true

    val hostView = mLayout ?: window.decorView
    hostView.postDelayed({
      Thread {
        val ok = nativeLoadSnapshot(slotName(slot))
        val why = if (ok) null else runCatching { nativeLastSnapshotError() }.getOrNull()
        runOnUiThread {
          if (ok) {
            writeSnapshotTitleFallback(slot)
          }
          val msg = if (slot == AutoSave.XEMU_SLOT) {
            if (ok) getString(R.string.auto_save_continued)
            else getString(R.string.auto_save_continue_failed, why ?: "")
          } else if (ok) {
            getString(R.string.snapshot_loaded, slot)
          } else if (!why.isNullOrBlank()) {
            getString(R.string.snapshot_failed_reason, slot, why)
          } else {
            getString(R.string.snapshot_load_failed, slot)
          }
          Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        }
      }.start()
      startupSnapshotSlot = null
    }, 2500)
  }

  private fun registerVirtualController() {
    try {
      // Register the virtual on-screen controller as a joystick device
      // Device ID: -2, Name: "On-Screen Controller"
      SDLControllerManager.nativeAddJoystick(
        -2, // device_id
        "On-Screen Controller", // name
        "Virtual touchscreen controller", // desc
        0x045e, // vendor_id (Microsoft)
        0x028e, // product_id (Xbox 360 Controller)
        0xFFFF, // button_mask (all buttons)
        6, // naxes (left X/Y, right X/Y, left trigger, right trigger)
        0x3F, // axis_mask (6 axes)
        0, // nhats
        false, // can_rumble
        false, // has_rgb_led
        false, // has_accelerometer
        false  // has_gyroscope
      )
      DebugLog.d("MainActivity") { "Virtual controller registered successfully" }
    } catch (e: Exception) {
      DebugLog.e("MainActivity", e) { "Failed to register virtual controller: ${e.message}" }
    }
  }

  private fun setupControllerDetection() {
    inputManager = getSystemService(Context.INPUT_SERVICE) as InputManager
    inputManager?.registerInputDeviceListener(this, null)
    
    // Check for already connected controllers
    checkForPhysicalControllers()
  }

  private fun checkForPhysicalControllers() {
    val deviceIds = inputManager?.inputDeviceIds ?: return
    hasPhysicalController = deviceIds.any { deviceId ->
      val device = inputManager?.getInputDevice(deviceId)
      isGameController(device)
    }
    updateControllerVisibility()
  }

  private fun isGameController(device: InputDevice?): Boolean {
    if (device == null) return false
    
    val sources = device.sources
    
    // Check if device is a gamepad or joystick
    return ((sources and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
           ((sources and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
  }

  private fun updateControllerVisibility() {
    // Show on-screen controller only if no physical controller is connected
    val shouldShow = !hasPhysicalController
    
    if (shouldShow != isControllerVisible) {
      isControllerVisible = shouldShow
      swipeUpGestureRecognizer.reset()
      if (!isEditingTouchLayout()) {
        onScreenController?.visibility = if (shouldShow) View.VISIBLE else View.GONE
      }
    }
  }

  // InputDeviceListener callbacks
  override fun onInputDeviceAdded(deviceId: Int) {
    val device = inputManager?.getInputDevice(deviceId)
    if (isGameController(device)) {
      hasPhysicalController = true
      updateControllerVisibility()
    }
  }

  override fun onInputDeviceRemoved(deviceId: Int) {
    // Recheck all devices to see if any controllers remain
    checkForPhysicalControllers()
  }

  override fun onInputDeviceChanged(deviceId: Int) {
    // Recheck all devices in case configuration changed
    checkForPhysicalControllers()
  }

  override fun onDestroy() {
    DebugLog.i(TAG) { "onDestroy()" }
    pendingCloseAction = PendingCloseAction.NONE
    fpsHandler.removeCallbacks(fpsRunnable)
    fpsHandler.removeCallbacks(lanEventRunnable)
    lanMulticastLock?.let { lock -> runCatching { if (lock.isHeld) lock.release() } }
    lanMulticastLock = null
    swipeUpGestureRecognizer.reset()
    resumeEmulationOnMenuDismiss = false
    inGameMenuDialog?.dismiss()
    inGameMenuDialog = null

    inputManager?.unregisterInputDeviceListener(this)
    window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    super.onDestroy()
  }

  override fun onUserLeaveHint() {
    DebugLog.i(TAG) { "onUserLeaveHint()" }
    super.onUserLeaveHint()
  }

  override fun onTrimMemory(level: Int) {
    DebugLog.i(TAG) { "onTrimMemory(level=$level)" }
    super.onTrimMemory(level)
  }

  override fun onLowMemory() {
    DebugLog.w(TAG) { "onLowMemory()" }
    super.onLowMemory()
  }

  // Manual control methods (for settings/preferences)
  fun toggleOnScreenController() {
    isControllerVisible = !isControllerVisible
    onScreenController?.visibility = if (isControllerVisible) View.VISIBLE else View.GONE
  }

  fun showOnScreenController() {
    isControllerVisible = true
    onScreenController?.visibility = View.VISIBLE
  }

  fun hideOnScreenController() {
    isControllerVisible = false
    onScreenController?.visibility = View.GONE
  }

  fun forceUpdateControllerVisibility() {
    checkForPhysicalControllers()
  }

  private fun handleGamepadMenuCombo(event: KeyEvent): Boolean {
    if (!isGamepadKeyEvent(event)) {
      return false
    }

    val isStartKey = event.keyCode == KeyEvent.KEYCODE_BUTTON_START
    val isSelectKey = event.keyCode == KeyEvent.KEYCODE_BUTTON_SELECT ||
      event.keyCode == KeyEvent.KEYCODE_BACK
    if (!isStartKey && !isSelectKey) {
      return false
    }

    when (event.action) {
      KeyEvent.ACTION_DOWN -> {
        if (isStartKey) {
          startButtonDown = true
        }
        if (isSelectKey) {
          selectButtonDown = true
        }

        if (!comboTriggered && event.repeatCount == 0 &&
          startButtonDown && selectButtonDown) {
          comboTriggered = true
          showInGameMenu()
          return true
        }
      }
      KeyEvent.ACTION_UP -> {
        if (isStartKey) {
          startButtonDown = false
        }
        if (isSelectKey) {
          selectButtonDown = false
        }
        if (!startButtonDown || !selectButtonDown) {
          comboTriggered = false
        }
      }
    }

    return comboTriggered
  }

  private fun isGamepadKeyEvent(event: KeyEvent): Boolean {
    val source = event.source
    return ((source and InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD) ||
      ((source and InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK)
  }

  private external fun nativeSaveSnapshot(name: String): Boolean
  private external fun nativeLoadSnapshot(name: String): Boolean
  private external fun nativeLastSnapshotError(): String?
  private external fun nativeRebootSystem()
  private external fun nativeGetFps(): Int
  private external fun nativePollLanEvent(): Long
  private external fun nativeSetLightGun(x: Float, y: Float, down: Boolean)
  private external fun nativeSetControllerRemap(table: IntArray?)
  private external fun nativePauseEmulation()
  private external fun nativeResumeEmulation()
  private external fun nativeSetReturnToLibraryOnExit(enable: Boolean)
  private external fun nativeExitEmulation()
  private external fun nativeDumpDiagFrames(numFrames: Int)

  private fun slotName(slot: Int) = if (slot == AutoSave.XEMU_SLOT) AutoSave.XEMU_SNAPSHOT else "android_slot_$slot"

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

  private fun snapshotPreviewTitleFile(slot: Int): File =
    File(snapshotPreviewDir(), "${slotName(slot)}.title")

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
    val prefs = getSharedPreferences("x1box_prefs", MODE_PRIVATE)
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

  private fun writeSnapshotTitleFallback(slot: Int) {
    val file = snapshotPreviewTitleFile(slot)
    if (runCatching { file.exists() && file.readText(Charsets.UTF_8).trim().isNotEmpty() }.getOrDefault(false)) {
      return
    }

    val title = fallbackCurrentGameName().trim()
    if (title.isEmpty() || title == getString(R.string.snapshot_unknown_game)) {
      return
    }

    runCatching {
      val dir = snapshotPreviewDir()
      if (!dir.exists()) {
        dir.mkdirs()
      }
      file.writeText(title, Charsets.UTF_8)
    }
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
    return AutoSave.decodeXemuThumbnail(sourceFile)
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

  private fun runSnapshotOperation(slot: Int, save: Boolean, onDone: () -> Unit = {}) {
    Thread {
      val ok = if (save) nativeSaveSnapshot(slotName(slot)) else nativeLoadSnapshot(slotName(slot))
      val why = if (ok) null else runCatching { nativeLastSnapshotError() }.getOrNull()
      runOnUiThread {
        if (ok) {
          writeSnapshotTitleFallback(slot)
        }
        val msg = if (!ok && !why.isNullOrBlank()) {
          getString(R.string.snapshot_failed_reason, slot, why)
        } else if (save) {
          if (ok) getString(R.string.snapshot_saved, slot) else getString(R.string.snapshot_save_failed)
        } else {
          if (ok) getString(R.string.snapshot_loaded, slot) else getString(R.string.snapshot_load_failed, slot)
        }
        Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
        hideSystemUI()
        resumeEmulationIfSafe()
        onDone()
      }
    }.start()
  }

  private fun showSnapshotSlotDialog(save: Boolean) {
    val previews = loadSnapshotSlotPreviews()
    val listView = ListView(this)
    lateinit var dialog: AlertDialog
    var operationStarted = false

    val adapter = object : BaseAdapter() {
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

    listView.adapter = adapter
    listView.setOnItemClickListener { _, _, position, _ ->
      val slot = previews[position].slot
      operationStarted = true
      dialog.dismiss()
      runSnapshotOperation(slot, save)
    }

    dialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(
        if (save) getString(R.string.snapshot_select_save_slot)
        else getString(R.string.snapshot_select_load_slot)
      )
      .setView(listView)
      .setNegativeButton(android.R.string.cancel, null)
      .setOnDismissListener {
        hideSystemUI()
        if (!operationStarted) {
          resumeEmulationIfSafe()
        }
      }
      .create()

    dialog.show()
  }

  private fun showSaveStateDialog() {
    showSnapshotSlotDialog(save = true)
  }

  private fun showLoadStateDialog() {
    showSnapshotSlotDialog(save = false)
  }

  private fun showRebootSystemConfirmation() {
    var confirmed = false
    MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(R.string.in_game_menu_reboot_title)
      .setMessage(R.string.in_game_menu_reboot_message)
      .setPositiveButton(R.string.in_game_menu_reboot_action) { _, _ ->
        confirmed = true
        onScreenController?.resetAllInputs()
        nativeRebootSystem()
      }
      .setNegativeButton(android.R.string.cancel, null)
      .setOnDismissListener {
        hideSystemUI()
        if (!confirmed) {
          resumeEmulationIfSafe()
        }
      }
      .show()
  }

  private fun showInGameMenu() {
    swipeUpGestureRecognizer.reset()
    if (inGameMenuDialog?.isShowing == true || isEditingTouchLayout()) {
      return
    }
    nativePauseEmulation()
    resumeEmulationOnMenuDismiss = true

    val dp = resources.displayMetrics.density
    lateinit var dialog: androidx.appcompat.app.AlertDialog
    /* resumeAfterDismiss: the menu's dismissal resumes the game (else the action's own dialog does) */
    class Entry(val item: InGameMenuGrid.Item, val resumeAfterDismiss: Boolean)
    fun entry(label: String, icon: Int, resumeAfterDismiss: Boolean = false, action: () -> Unit) =
      Entry(InGameMenuGrid.Item(label, icon, action), resumeAfterDismiss)

    val entries = listOf(
      entry(getString(R.string.in_game_menu_resume), R.drawable.ic_xemu_play, resumeAfterDismiss = true) {},
      entry(
        getString(if (isControllerVisible) R.string.in_game_menu_hide_touch_controls else R.string.in_game_menu_show_touch_controls),
        R.drawable.ic_menu_touch,
        resumeAfterDismiss = true,
      ) { toggleOnScreenController() },
      entry(getString(R.string.in_game_menu_remap_controller), R.drawable.ic_xemu_gamepad) {
        ControllerRemap.showEditor(
          this,
          hotkeyActions = XEMU_HOTKEYS,
          onChanged = ::applyControllerRemap,
          onHotkeysChanged = hotkeys::setBindings,
          onDismiss = {
            hideSystemUI()
            resumeEmulationIfSafe()
          },
        )
      },
      entry(getString(R.string.in_game_menu_edit_touch_layout), R.drawable.ic_menu_edit) { startTouchLayoutEditor() },
      entry(getString(R.string.in_game_menu_save_state), R.drawable.ic_menu_save) { showSaveStateDialog() },
      entry(getString(R.string.in_game_menu_load_state), R.drawable.ic_xemu_history) { showLoadStateDialog() },
      entry(getString(R.string.in_game_menu_reboot_system), R.drawable.ic_menu_reboot) { showRebootSystemConfirmation() },
      entry(getString(R.string.in_game_menu_exit_to_library), R.drawable.ic_xemu_grid_view) { exitToGameLibrary() },
      entry(getString(R.string.in_game_menu_quit_app), R.drawable.ic_menu_power) { quitApp() },
    )
    val buttonList = InGameMenuGrid.build(this, entries.map { it.item }) { picked ->
      resumeEmulationOnMenuDismiss = entries.first { it.item === picked }.resumeAfterDismiss
      dialog.dismiss()
      picked.action()
    }

    val scrollContainer = NestedScrollView(this).apply {
      isFillViewport = true
      overScrollMode = View.OVER_SCROLL_IF_CONTENT_SCROLLS
      addView(
        buttonList,
        ViewGroup.LayoutParams(
          ViewGroup.LayoutParams.MATCH_PARENT,
          ViewGroup.LayoutParams.WRAP_CONTENT
        )
      )
    }

    dialog = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setTitle(getString(R.string.in_game_menu_title))
      .setView(scrollContainer)
      .setOnDismissListener {
        inGameMenuDialog = null
        hideSystemUI()
        if (resumeEmulationOnMenuDismiss) {
          resumeEmulationIfSafe()
        }
        resumeEmulationOnMenuDismiss = false
      }
      .create()

    inGameMenuDialog = dialog
    dialog.show()
  }

  private fun applyControllerRemap(map: Map<ControllerRemap.XboxInput, ControllerRemap.Source>) {
    runCatching { nativeSetControllerRemap(ControllerRemap.toNativeTable(map)) }
      .onFailure { DebugLog.e(TAG, it) { "Failed to apply controller remap: ${it.message}" } }
  }

  private fun isEditingTouchLayout(): Boolean = touchLayoutToolbar != null

  /**
   * Layout editor: the game stays paused (the menu was dismissed without
   * resuming) while the overlay is dragged around, and resumes on Done.
   */
  private fun startTouchLayoutEditor() {
    val controller = onScreenController ?: return
    val host = mLayout ?: return
    controller.visibility = View.VISIBLE
    controller.editMode = true

    val dp = resources.displayMetrics.density
    fun toolbarButton(label: String, onClick: () -> Unit) = MaterialButton(this).apply {
      text = label
      isAllCaps = false
      minWidth = 0
      minimumWidth = 0
      setPadding((14 * dp).toInt(), 0, (14 * dp).toInt(), 0)
      setOnClickListener { onClick() }
      layoutParams = LinearLayout.LayoutParams(
        LinearLayout.LayoutParams.WRAP_CONTENT,
        LinearLayout.LayoutParams.WRAP_CONTENT
      ).also { it.marginEnd = (6 * dp).toInt() }
    }

    val opacitySteps = floatArrayOf(1.0f, 0.85f, 0.7f, 0.55f, 0.4f, 0.25f)
    fun opacityLabel() = getString(
      R.string.touch_layout_opacity,
      (controller.alpha * 100).roundToInt()
    )

    val smaller = toolbarButton(getString(R.string.touch_layout_smaller)) { controller.scaleSelected(1f / 1.1f) }
    val larger = toolbarButton(getString(R.string.touch_layout_larger)) { controller.scaleSelected(1.1f) }
    val hide = toolbarButton(getString(R.string.touch_layout_hide)) { controller.toggleSelectedVisibility() }
    lateinit var opacity: MaterialButton
    opacity = toolbarButton(opacityLabel()) {
      val i = opacitySteps.indexOfFirst { kotlin.math.abs(it - controller.alpha) < 0.01f }
      controller.alpha = opacitySteps[(i + 1) % opacitySteps.size]
      controllerSettings.controllerOpacity = controller.alpha
      opacity.text = opacityLabel()
    }
    val reset = toolbarButton(getString(R.string.touch_layout_reset)) {
      MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
        .setMessage(R.string.touch_layout_reset_message)
        .setPositiveButton(R.string.touch_layout_reset) { _, _ ->
          controller.resetLayout()
          controller.alpha = 1f
          controllerSettings.controllerOpacity = 1f
          opacity.text = opacityLabel()
        }
        .setNegativeButton(android.R.string.cancel, null)
        .setOnDismissListener { hideSystemUI() }
        .show()
    }
    val done = toolbarButton(getString(R.string.touch_layout_done)) { finishTouchLayoutEditor() }

    fun updateSelectionButtons(element: OnScreenController.Element?) {
      val hasSelection = element != null
      smaller.isEnabled = hasSelection
      larger.isEnabled = hasSelection
      hide.isEnabled = hasSelection
      hide.text = getString(
        if (controller.isSelectedVisible()) R.string.touch_layout_hide else R.string.touch_layout_show
      )
    }
    controller.onSelectionChanged = ::updateSelectionButtons
    updateSelectionButtons(null)

    val row = LinearLayout(this).apply {
      orientation = LinearLayout.HORIZONTAL
      setPadding((8 * dp).toInt(), (6 * dp).toInt(), (8 * dp).toInt(), (6 * dp).toInt())
      setBackgroundColor(Color.argb(200, 20, 20, 20))
      listOf(smaller, larger, hide, opacity, reset, done).forEach(::addView)
    }
    val toolbar = HorizontalScrollView(this).apply {
      isHorizontalScrollBarEnabled = false
      addView(row)
    }
    val params = RelativeLayout.LayoutParams(
      RelativeLayout.LayoutParams.WRAP_CONTENT,
      RelativeLayout.LayoutParams.WRAP_CONTENT
    ).apply {
      addRule(RelativeLayout.ALIGN_PARENT_TOP)
      addRule(RelativeLayout.CENTER_HORIZONTAL)
      topMargin = (8 * dp).toInt()
    }
    host.addView(toolbar, params)
    touchLayoutToolbar = toolbar
  }

  private fun finishTouchLayoutEditor() {
    val toolbar = touchLayoutToolbar ?: return
    (toolbar.parent as? ViewGroup)?.removeView(toolbar)
    touchLayoutToolbar = null
    onScreenController?.apply {
      onSelectionChanged = null
      editMode = false
      visibility = if (isControllerVisible) View.VISIBLE else View.GONE
    }
    hideSystemUI()
    resumeEmulationIfSafe()
  }

  private fun shouldHandleActivitySwipeMenu(): Boolean {
    return !isControllerVisible && inGameMenuDialog?.isShowing != true && !isEditingTouchLayout()
  }

  private fun currentGestureHostHeight(): Float {
    val hostHeight = mLayout?.height ?: window.decorView.height
    return max(hostHeight, 1).toFloat()
  }

  private fun exitToGameLibrary() {
    autoSaveThen { requestClose(PendingCloseAction.RETURN_TO_LIBRARY) }
  }

  private fun quitApp() {
    autoSaveThen { requestClose(PendingCloseAction.QUIT_APP) }
  }

  private val sessionStartedAt = SystemClock.uptimeMillis()
  private var autoSaveStarted = false

  /**
   * Auto-save on exit (AutoSave): the snapshot "android_auto" first, with the game it
   * belongs to beside it, then [done]. Skipped for the dashboard and for a session too
   * short to have reached anything.
   */
  private fun autoSaveThen(done: () -> Unit) {
    if (autoSaveStarted || pendingCloseAction != PendingCloseAction.NONE) return
    val prefs = getSharedPreferences("x1box_prefs", MODE_PRIVATE)
    val disc = AutoSave.xemuDiscKey(prefs.getString("dvdUri", null), prefs.getString("dvdPath", null))
    if (!AutoSave.isEnabled(this) || disc == null ||
      SystemClock.uptimeMillis() - sessionStartedAt < AUTO_SAVE_MIN_SESSION_MS) {
      done()
      return
    }
    autoSaveStarted = true
    nativePauseEmulation()
    val pad = (20 * resources.displayMetrics.density).toInt()
    val row = LinearLayout(this).apply {
      orientation = LinearLayout.HORIZONTAL
      gravity = Gravity.CENTER_VERTICAL
      setPadding(pad, pad, pad, pad)
      addView(android.widget.ProgressBar(this@MainActivity))
      addView(TextView(this@MainActivity).apply {
        setText(R.string.auto_save_saving)
        setPadding(pad, 0, 0, 0)
        setTextSize(TypedValue.COMPLEX_UNIT_SP, 16f)
      })
    }
    val progress = MaterialAlertDialogBuilder(this, R.style.ThemeOverlay_Xemu_RoundedDialog)
      .setView(row)
      .setCancelable(false)
      .show()
    Thread {
      val ok = nativeSaveSnapshot(AutoSave.XEMU_SNAPSHOT)
      val why = if (ok) null else runCatching { nativeLastSnapshotError() }.getOrNull()
      runOnUiThread {
        if (ok) {
          AutoSave.rememberXemuGame(this, disc)
        } else {
          AutoSave.forgetXemuGame(this)
          Toast.makeText(this, getString(R.string.auto_save_failed, why ?: ""), Toast.LENGTH_LONG).show()
        }
        runCatching { progress.dismiss() }
        done()
      }
    }.start()
  }

  private fun requestClose(action: PendingCloseAction) {
    if (pendingCloseAction != PendingCloseAction.NONE) {
      return
    }
    pendingCloseAction = action
    nativeSetReturnToLibraryOnExit(action == PendingCloseAction.RETURN_TO_LIBRARY)
    if (action == PendingCloseAction.RETURN_TO_LIBRARY) {
      // Launch the library activity in a fresh task BEFORE tearing down the
      // emulator. The native side calls _exit() once QEMU stops, which kills
      // this process — Android will then bring the already-queued
      // GameLibraryActivity to the foreground in its own process.
      val intent = Intent(applicationContext, GameLibraryActivity::class.java).apply {
        addFlags(
          Intent.FLAG_ACTIVITY_NEW_TASK or
            Intent.FLAG_ACTIVITY_CLEAR_TOP or
            Intent.FLAG_ACTIVITY_SINGLE_TOP
        )
      }
      applicationContext.startActivity(intent)
    }
    nativeExitEmulation()
    if (action == PendingCloseAction.QUIT_APP) {
      moveTaskToBack(true)
    } else {
      // The library joins this task, so drop the game screen from the back
      // stack; otherwise Back/B from the library returns to a dead emulator.
      finish()
    }
    // Native teardown ends with _exit(). If shutdown ever wedges instead,
    // don't leave a black, unresponsive emulator behind: kill the process.
    Handler(Looper.getMainLooper()).postDelayed({
      android.util.Log.w(TAG, "Emulator did not exit after close request; killing process")
      android.os.Process.killProcess(android.os.Process.myPid())
    }, EXIT_WATCHDOG_MS)
  }

  override fun getLibraries(): Array<String> = arrayOf(
    "SDL3",
    "xemu",
  )
}
