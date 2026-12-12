// Caption actions post native messages so closing cannot destroy the WebView
// while its synchronous host-object invocation is still on the stack.
function minimizeWindow() {
  window.chrome.webview.hostObjects.sync.host.MinimizeWindow();
}
function closeWindow() {
  window.chrome.webview.hostObjects.sync.host.CloseWindow();
}

// ================================================================
// Composition root + bootstrap — the only file with executable top-level
// code. Every other module is a factory whose deps parameter declares its
// exact imports; the build order below IS the dependency order. The two
// cycles in the module graph are broken with registration hooks instead of
// direct constructor references:
//   nav.onEnter            — settings/faces/logs register their tab-entry
//                            loaders (each needs switchTab from navigation)
//   accountRefresh.onChanged — faces registers its post-refresh reload
//                            (faces needs accountRefresh.check on load)
// ================================================================
function buildEnrollmentApp(deps) {
  var {host, syncSelects} = deps;
  var timers = deps.timers || window;
  var ui = createUiCommon({host});
  var {showBanner, setCaption, showAppModal, escapeHtml} = ui;
  var previewCtl = createPreview({
    host, showBanner, beginPreviewStatus: ui.beginPreviewStatus,
    canReconnect: function() { return nav.tab() === 'cam' && !captureCtl.isActive(); }
  });
  var captureCtl = createCaptureCtl({timers});
  var consent = createConsentGate({
    host, previewCtl, ui,
    onWithdraw: function() { accountRefresh.cancel(); captureUi.resetCaptureUi(); }
  });
  var nav = createNavigation({
    host, captureCtl, previewCtl, showBanner,
    onLeave: function() { accountRefresh.cancel(); },
    showConsentRequired: consent.showConsentRequired
  });
  var {switchTab, showScreen} = nav;
  var accountRefresh = createAccountRefreshModule({host, timers, showBanner, withBusy: ui.withBusy});
  var faces = createFacesModule({
    host, showBanner, showAppModal, escapeHtml, switchTab,
    query: accountRefresh.query, checkAccountRefresh: accountRefresh.check
  });
  var enrollSave = createEnrollSaveModule({
    host, showBanner, setCaption, captureCtl, showScreen, previewCtl,
    withBusy: function(buttons, spinner, work) {
      ui.withBusy(buttons, spinner, consent.guardCurrent(work));
    }
  });
  var captureUi = createCaptureUi({
    host, showBanner, setCaption, captureCtl, switchTab, showScreen, previewCtl,
    requireConsent: consent.ensure, showAppendScreen: enrollSave.showAppendScreen,
    query: function(tab, done) { accountRefresh.query(tab, consent.guardCurrent(done)); }
  });
  var settings = createSettingsModule({
    host, showBanner, previewCtl, guardCurrent: consent.guardCurrent, syncSelects
  });
  var logs = createLogsModule({host, escapeHtml});
  var theme = createThemeCtl({host});

  nav.onEnter('settings', settings.load);
  nav.onEnter('faces', faces.load);
  nav.onEnter('logs', logs.refresh);
  accountRefresh.onChanged(faces.load);

  return {
    host, ui, previewCtl, consent, captureCtl, nav, accountRefresh,
    faces, enrollSave, captureUi, settings, logs, theme
  };
}

// Bootstrap: build against the real WebView2 host, publish the event surface
// consumed by index.html.in's inline handlers, and start the page. The var
// list below is the page's ENTIRE global surface (plus consoleApp itself) —
// everything else now lives inside module closures.
var customSelect = createCustomSelectModule();
var consoleApp = buildEnrollmentApp({
  host: window.chrome.webview.hostObjects.sync.host,
  timers: window,
  syncSelects: customSelect.refreshAll
});

var {switchTab} = consoleApp.nav;
var {reconnect: onPreviewReconnect} = consoleApp.previewCtl;
var {onCapture} = consoleApp.captureUi;
var {onSave, onPwdCancel, onAppendConfirm, onAppendCancel} = consoleApp.enrollSave;
var {goAddFace, onRenameFace, onDeleteFace, onClearAllFaces} = consoleApp.faces;
var {
  save: onSaveSettings, resetDefaults: onResetDefaults,
  onUnlockTierInput, onCamPickerConfirm, onCamPickerSkip
} = consoleApp.settings;
var {refresh: refreshLogs, copyLogs, clearLogs} = consoleApp.logs;
var {onRefreshConfirm, onRefreshDismiss} = consoleApp.accountRefresh;
var {
  openLicenseViewer, closeLicenseViewer, showLicenseDocument,
  onModalOk, onModalCancel, onModalMid
} = consoleApp.ui;
var {
  accept: onConsentAccept, decline: onConsentDecline,
  statusMenu: onConsentStatus, openPrivacyNotice
} = consoleApp.consent;
var {toggle: toggleThemeMenu, pick: onThemePick} = consoleApp.theme;

consoleApp.ui.bindEnterKey('fld-pass', 'btn-save', consoleApp.enrollSave.onSave);
consoleApp.ui.bindEnterKey('fld-face-label', 'btn-save', consoleApp.enrollSave.onSave);
consoleApp.ui.bindEnterKey('append-face-label', 'btn-append', consoleApp.enrollSave.onAppendConfirm);
consoleApp.ui.bindEnterKey('refresh-pass', 'refresh-confirm', consoleApp.accountRefresh.onRefreshConfirm);

(function init() {
  var {host: H, nav, ui, previewCtl, captureCtl, logs, settings, theme, accountRefresh, consent} = consoleApp;

  // First synchronous action: the data-theme attribute must land before the
  // first paint so an explicit dark preference never flashes light.
  theme.init();
  lfApplyLanguage();

  customSelect.enhanceAll();

  try { document.getElementById('fld-user').value = H.GetUsername(); } catch(e) {}

  // The camera must not start before the per-user consent gate is accepted.
  // The startup prompts are deferred with it so they cannot cover the consent
  // dialog or race its overlay.
  consent.init(function() {
    // StartPreview is a synchronous host call — opening the device plus
    // loading the four ONNX sessions can hold the renderer for seconds.
    // Defer it past page load + reveal so the UI comes up first; the
    // cam-loading overlay shown by markCameraPending stands in ("正在启动
    // 摄像头...") until the first frame arrives. The tab guard keeps a user
    // who switched away within the delay from powering the camera on
    // behind another screen. The prompt timers below keep their head start
    // so they still land before the camera takes over.
    setTimeout(consent.guardCurrent(function() {
      if (nav.tab() === 'cam') previewCtl.restartPreview();
    }), 450);

    // If the account was converted from MSA→local with a stale record, surface
    // the refresh prompt at startup (before the camera preview takes over).
    setTimeout(consent.guardCurrent(function() { if (nav.tab() === "cam" && !captureCtl.isActive()) accountRefresh.startup(); }), 150);

    // First-run camera picker: if config has no camera_device AND multiple
    // cameras exist, prompt the user to choose one. Fresh installs (or users
    // who never touched settings) may not know the camera dropdown exists.
    setTimeout(consent.guardCurrent(function() {
      try {
        var cfg = JSON.parse(H.GetConfig());
        if (!cfg.camera_device) settings.showCamPicker();
      } catch(e) {}
    }), 300);
  });

  setInterval(function() {
    if (!previewCtl.isReady()) return;
    if (captureCtl.isActive()) return;  // sequence in flight — the capture poll owns the tag
    try {
      var st = JSON.parse(H.GetCaptureStatus());
      // Only after the whole sequence has ended do we show the running total.
      // A cancelled capture (st.cancelled) leaves a partial total behind —
      // don't resurrect it after the user asked to reset to zero. Same for
      // an ended capture flow: the total is stale once the
      // confirm/cancel/save screen was left.
      if (st.done && st.total > 0 && !st.livenessChecking && !st.cancelled && captureCtl.canShowIdleTotal()) {
        ui.setCaption(lfT("capture_count", {count: st.total}));
      }
    } catch(e) {}
  }, 300);

  // Auto-refresh log viewer every 2 seconds when logs tab is active
  setInterval(function() {
    if (nav.tab() === 'logs') logs.refresh();
  }, 2000);
})();
