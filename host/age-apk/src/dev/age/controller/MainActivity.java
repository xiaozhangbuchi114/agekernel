package dev.age.controller;

import android.app.Activity;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.provider.MediaStore;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * AGE controller.
 *
 * Three pages: runtime info, modules, and API. All UI text is resolved from
 * res/values(-zh) and follows the system language. Modules are stored in the
 * app's private directory and reloaded after AGE restarts with a new boot
 * generation.
 */
public final class MainActivity extends Activity {
    private static final int REQUEST_PICK_MODULE = 0x41;
    private static final int REQUEST_PICK_BOOT = 0x42;
    private static final String PREFS = "age";
    private static final String PREF_RESTORED_GENERATION = "restored_generation";

    /** Native IPC opcodes matching age_ipc_opcode. */
    private static final String[] NATIVE_OPCODES = {
            "PING", "GET_INFO", "XOX_LOAD", "XOX_UNLOAD", "XOX_LIST",
            "MARK_STABLE", "SERVICE_CALL", "ASYNC_SERVICE_REGISTER",
            "ASYNC_SERVICE_UNREGISTER", "LOG_READ", "XOX_UPDATE",
    };
    /** First five opcodes exercised by the controller UI. */
    private static final int NATIVE_VERIFIED = 5;

    /** The 35 members of struct age_xox_runtime, in header order. */
    private static final String[][] XOX_GROUPS = {
            {"service", "service_publish", "service_acquire", "service_unpublish",
                    "service_call", "query_interface"},
            {"async", "async_submit", "async_submit_priority", "async_take",
                    "event_subscribe", "event_poll"},
            {"memory", "heartbeat", "memory_alloc", "memory_free", "memory_watch", "panic"},
            {"diagnostics", "agent_resolve", "phys_read", "phys_write", "translate",
                    "kernel_profile_install", "process_root", "vaddr_to_paddr",
                    "module_find", "module_iterate"},
            {"process", "process_self", "process_info", "snapshot_begin", "snapshot_end",
                    "task_open", "task_read", "task_write", "memory_regions"},
            {"thread", "thread_create", "thread_info", "thread_yield", "thread_sleep",
                    "thread_park", "thread_unpark", "thread_exit"},
            {"patch", "patch_begin", "patch_stage", "patch_commit", "patch_remove",
                    "handle_close"},
    };
    private static final int XOX_API_TOTAL = 35;
    /** Items that need a kernel profile (return EINVAL/ENOTSUP when absent). */
    private static final String[] XOX_NEEDS_PROFILE = {
            "kernel_profile_install", "process_root", "task_open", "memory_regions",
    };

    private static final int STATE_OK = 0;
    private static final int STATE_OFF = 1;
    private static final int STATE_ERROR = 2;

    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final ExecutorService catalogWorker = Executors.newSingleThreadExecutor();
    private final Handler ui = new Handler(Looper.getMainLooper());

    private Ui kit;
    private AgeBridge bridge;
    private ModuleStore store;
    private SharedPreferences prefs;

    private FrameLayout pageHost;
    private LinearLayout navBar;
    private final LinearLayout[] navPills = new LinearLayout[3];
    private final TextView[] navLabels = new TextView[3];
    private final View[] navIcons = new View[3];
    private View fab;

    private ScrollView homeScroll;
    private ScrollView modulesScroll;
    private ScrollView apiScroll;
    private LinearLayout homeContent;
    private LinearLayout modulesContent;
    private LinearLayout apiContent;

    private int currentTab = -1;
    private AgeBridge.Status lastStatus;
    private List<AgeBridge.Module> lastModules = new ArrayList<>();
    private List<AgeBridge.Service> lastServices = new ArrayList<>();
    private String lastError;
    private String rootUid = "";
    private boolean bridgeDeployed;
    private boolean saActive;
    private String lastAction = "";
    private boolean restoring;
    private String bootPatchStatus = "";
    private boolean bootPatchBusy;
    private boolean bootPatchFailed;
    private boolean catalogRequested;
    private boolean catalogLoading;
    private List<ModuleCatalog.Entry> catalogEntries = new ArrayList<>();
    private String catalogError;
    private String catalogInstalling;
    private boolean catalogExpanded;
    private boolean catalogAnimating;
    private LinearLayout catalogDetails;
    private TextView catalogToggle;
    private boolean homeDirty = true;
    private boolean modulesDirty = true;
    private boolean apiDirty = true;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        kit = new Ui(this);
        bridge = new AgeBridge(this);
        try {
            SaNative.prepare();
        } catch (IOException ignored) {
            // SA unavailable; LKM fallback still works after root deploy.
        }
        store = new ModuleStore(this);
        prefs = getSharedPreferences(PREFS, MODE_PRIVATE);
        getWindow().setStatusBarColor(Ui.BG);
        getWindow().setNavigationBarColor(Ui.BG);

        setContentView(buildShell());
        buildPages();
        selectTab(0);
        refresh();
    }

    // ---------------------------------------------------------------- Shell

    private View buildShell() {
        LinearLayout root = kit.vertical();
        root.setBackgroundColor(Ui.BG);
        root.addView(buildAppBar());

        pageHost = new FrameLayout(this);
        root.addView(pageHost, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));

        root.addView(buildNavBar());
        return root;
    }

    private View buildAppBar() {
        LinearLayout bar = kit.horizontal();
        bar.setPadding(kit.dp(22), kit.dp(22), kit.dp(22), kit.dp(8));

        LinearLayout brand = kit.vertical();
        TextView title = kit.bold(getString(R.string.app_title), 27f, Ui.TEXT);
        title.setLetterSpacing(0.12f);
        brand.addView(title);
        bar.addView(brand, new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        bar.addView(kit.chip(getString(R.string.app_badge),
                Ui.ON_PRIMARY_BG, Ui.PRIMARY_BG));
        return bar;
    }

    private View buildNavBar() {
        FrameLayout wrapper = new FrameLayout(this);
        wrapper.setBackgroundColor(Ui.BG);
        wrapper.setPadding(kit.dp(12), kit.dp(6), kit.dp(12), kit.dp(12));

        navBar = kit.horizontal();
        navBar.setBackground(kit.rounded(Ui.CARD, 24, Ui.CARD_STROKE, 1));
        navBar.setPadding(kit.dp(8), kit.dp(8), kit.dp(8), kit.dp(8));
        navBar.setElevation(kit.dp(4));

        int[] icons = {Ui.ICON_HOME, Ui.ICON_MODULES, Ui.ICON_API};
        String[] labels = {getString(R.string.nav_home), getString(R.string.nav_modules),
                getString(R.string.nav_apis)};
        for (int index = 0; index < labels.length; index++) {
            final int target = index;

            LinearLayout item = kit.vertical();
            item.setGravity(Gravity.CENTER);
            item.setClickable(true);
            item.setOnClickListener(v -> selectTab(target));
            kit.pressable(item);

            LinearLayout pill = kit.horizontal();
            pill.setGravity(Gravity.CENTER);
            pill.setPadding(kit.dp(16), kit.dp(5), kit.dp(16), kit.dp(5));
            View icon = kit.icon(icons[index], Ui.MUTED, 22);
            pill.addView(icon);
            item.addView(pill);

            TextView label = kit.title(labels[index], 11f);
            label.setTextColor(Ui.MUTED);
            LinearLayout.LayoutParams labelParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            labelParams.topMargin = kit.dp(4);
            label.setLayoutParams(labelParams);
            item.addView(label);

            navPills[index] = pill;
            navLabels[index] = label;
            navIcons[index] = icon;
            navBar.addView(item, new LinearLayout.LayoutParams(0,
                    LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        }
        wrapper.addView(navBar, new FrameLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        return wrapper;
    }

    private void selectTab(int tab) {
        if (currentTab == tab) {
            return;
        }
        int previous = currentTab;
        currentTab = tab;
        for (int index = 0; index < navLabels.length; index++) {
            boolean selected = index == tab;
            android.graphics.drawable.GradientDrawable pillShape =
                    new android.graphics.drawable.GradientDrawable();
            pillShape.setCornerRadius(kit.dp(18));
            pillShape.setColor(selected ? Ui.PRIMARY_BG : 0x00000000);
            navPills[index].setBackground(pillShape);
            navLabels[index].setTextColor(selected ? Ui.ON_PRIMARY_BG : Ui.MUTED);
            kit.tintIcon(navIcons[index], selected ? Ui.ON_PRIMARY_BG : Ui.MUTED);
        }

        ScrollView target = tab == 0 ? homeScroll
                : tab == 1 ? modulesScroll : apiScroll;
        View oldPage = previous == 0 ? homeScroll
                : previous == 1 ? modulesScroll
                : previous == 2 ? apiScroll : null;

        // Render while the incoming page is still hidden so old content never flashes.
        renderCurrentPage();

        if (tab == 1) {
            View fabView = buildFab();
            fabView.setVisibility(View.VISIBLE);
            fabView.setAlpha(0f);
            fabView.setScaleX(0.8f);
            fabView.setScaleY(0.8f);
            fabView.animate().alpha(1f).scaleX(1f).scaleY(1f)
                    .setStartDelay(80L).setDuration(220)
                    .setInterpolator(new android.view.animation.DecelerateInterpolator(1.6f))
                    .start();
        } else if (fab != null) {
            fab.animate().cancel();
            fab.setVisibility(View.GONE);
        }

        final int targetTab = tab;
        if (oldPage != null && oldPage != target) {
            oldPage.animate().cancel();
            oldPage.animate().alpha(0f).translationY(-kit.dp(8))
                    .setDuration(130)
                    .setInterpolator(new android.view.animation.DecelerateInterpolator(1.4f))
                    .withEndAction(() -> {
                        if (currentTab == targetTab) {
                            oldPage.setVisibility(View.INVISIBLE);
                        }
                    }).start();
        }
        target.animate().cancel();
        target.setVisibility(View.VISIBLE);
        target.setAlpha(0f);
        target.setTranslationY(kit.dp(14));
        target.animate().alpha(1f).translationY(0f)
                .setDuration(220)
                .setInterpolator(new android.view.animation.DecelerateInterpolator(1.4f))
                .start();
    }

    private View buildFab() {
        if (fab == null) {
            fab = kit.fab(this::pickModule);
            fab.setContentDescription(getString(R.string.fab_install));
        }
        return fab;
    }

    private void buildPages() {
        homeScroll = buildScrollPage(28);
        homeContent = (LinearLayout) homeScroll.getChildAt(0);
        modulesScroll = buildScrollPage(96);
        modulesContent = (LinearLayout) modulesScroll.getChildAt(0);
        apiScroll = buildScrollPage(28);
        apiContent = (LinearLayout) apiScroll.getChildAt(0);

        pageHost.addView(homeScroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        pageHost.addView(modulesScroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        pageHost.addView(apiScroll, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));
        homeScroll.setVisibility(View.GONE);
        modulesScroll.setVisibility(View.GONE);
        apiScroll.setVisibility(View.GONE);

        FrameLayout.LayoutParams fabParams = new FrameLayout.LayoutParams(
                kit.dp(56), kit.dp(56), Gravity.END | Gravity.BOTTOM);
        fabParams.rightMargin = kit.dp(20);
        fabParams.bottomMargin = kit.dp(20);
        View fabView = buildFab();
        fabView.setVisibility(View.GONE);
        pageHost.addView(fabView, fabParams);
    }

    private ScrollView buildScrollPage(int bottomDp) {
        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        LinearLayout content = kit.vertical();
        content.setPadding(kit.dp(18), kit.dp(6), kit.dp(18), kit.dp(bottomDp));
        scroll.addView(content, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.WRAP_CONTENT));
        return scroll;
    }

    private void renderCurrentPage() {
        if (currentTab == 0) {
            if (!homeDirty) {
                return;
            }
            homeDirty = false;
            renderHome();
        } else if (currentTab == 1) {
            if (!modulesDirty) {
                return;
            }
            modulesDirty = false;
            renderModules();
        } else if (currentTab == 2) {
            if (!apiDirty) {
                return;
            }
            apiDirty = false;
            renderApis();
        }
    }

    private void invalidatePages() {
        homeDirty = true;
        modulesDirty = true;
        apiDirty = true;
    }

    // ---------------------------------------------------------------- Home

    private void addStat(LinearLayout parent, String label, String value, int index) {
        LinearLayout tile = kit.vertical();
        tile.setBackground(kit.rounded(Ui.CARD_HIGH, 14, Ui.CARD_STROKE, 1));
        tile.setPadding(kit.dp(12), kit.dp(10), kit.dp(12), kit.dp(10));
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        if (index > 0) {
            params.leftMargin = kit.dp(8);
        }
        tile.setLayoutParams(params);
        tile.addView(kit.text(label, 11f, Ui.MUTED));
        TextView valueView = kit.title(value, 14.5f);
        valueView.setSingleLine(true);
        valueView.setEllipsize(TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams valueParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        valueParams.topMargin = kit.dp(4);
        valueView.setLayoutParams(valueParams);
        tile.addView(valueView);
        parent.addView(tile);
    }

    private void renderHome() {
        LinearLayout content = homeContent;
        content.removeAllViews();

        boolean ready = lastStatus != null && lastStatus.number("runtime") == 2;
        LinearLayout statusCard = kit.card();
        statusCard.setBackground(kit.rounded(
                ready ? 0xFF151F19 : (lastStatus != null ? Ui.CARD : 0xFF201A1E),
                20,
                ready ? 0xFF2A4433 : (lastStatus != null ? Ui.CARD_STROKE : 0xFF3A2A32),
                1));
        LinearLayout body = kit.cardBody(statusCard, null);

        LinearLayout headline = kit.horizontal();
        headline.addView(kit.dot(ready ? Ui.OK : Ui.ERR, 10));
        LinearLayout.LayoutParams gap = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        gap.leftMargin = kit.dp(10);
        TextView headlineText = kit.bold(getString(ready
                ? R.string.state_running : R.string.state_disconnected), 20f,
                Ui.TEXT);
        headlineText.setLayoutParams(gap);
        headline.addView(headlineText);
        if (lastStatus != null) {
            String mode = lastStatus.values.get("mode");
            if (mode != null && !mode.isEmpty()) {
                headline.addView(kit.chip(mode, Ui.PRIMARY, 0xFF2A2440));
            }
        }
        body.addView(headline);

        if (lastStatus != null) {
            LinearLayout rowOne = kit.horizontal();
            LinearLayout.LayoutParams rowParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            rowParams.topMargin = kit.dp(14);
            rowOne.setLayoutParams(rowParams);
            addStat(rowOne, getString(R.string.label_abi),
                    abiLabel((int) lastStatus.number("abi")), 0);
            addStat(rowOne, getString(R.string.label_generation),
                    "g" + lastStatus.number("generation"), 1);
            body.addView(rowOne);

            LinearLayout rowTwo = kit.horizontal();
            LinearLayout.LayoutParams rowTwoParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            rowTwoParams.topMargin = kit.dp(8);
            rowTwo.setLayoutParams(rowTwoParams);
            addStat(rowTwo, getString(R.string.label_modules),
                    String.valueOf(lastStatus.number("modules")), 0);
            addStat(rowTwo, getString(R.string.label_cpu),
                    "0x" + Long.toHexString(lastStatus.number("mpidr")), 1);
            body.addView(rowTwo);
        } else {
            TextView reason = kit.text(lastError == null
                            ? getString(R.string.not_connected) : lastError,
                    12.5f, Ui.ERR);
            reason.setBackground(kit.rounded(Ui.ERR_BG, 12, 0xFF5B2B2B, 1));
            reason.setPadding(kit.dp(12), kit.dp(10), kit.dp(12), kit.dp(10));
            reason.setLineSpacing(0f, 1.15f);
            reason.setSingleLine(false);
            reason.setHorizontallyScrolling(false);
            LinearLayout.LayoutParams reasonParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            reasonParams.topMargin = kit.dp(12);
            reason.setLayoutParams(reasonParams);
            body.addView(reason);
        }
        content.addView(statusCard);
        kit.animateItemIn(statusCard, 0);

        LinearLayout bootCard = kit.card();
        LinearLayout bootBody = kit.cardBody(bootCard, null);
        LinearLayout bootHeader = kit.horizontal();
        bootHeader.addView(kit.title(getString(R.string.card_bootpatch), 16f),
                new LinearLayout.LayoutParams(0,
                        LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        bootHeader.addView(kit.chip(getString(R.string.bootpatch_no_root),
                Ui.OK, Ui.OK_BG));
        bootBody.addView(bootHeader);

        String stateText = bootPatchStatus.isEmpty()
                ? getString(R.string.bootpatch_idle) : bootPatchStatus;
        TextView bootState = kit.text(stateText, 12.5f,
                bootPatchFailed ? Ui.ERR : bootPatchBusy ? Ui.WARN : Ui.MUTED);
        bootState.setBackground(kit.rounded(
                bootPatchFailed ? Ui.ERR_BG : Ui.CARD_HIGH, 12,
                bootPatchFailed ? 0xFF5B2B2B : Ui.CARD_STROKE, 1));
        bootState.setPadding(kit.dp(12), kit.dp(10), kit.dp(12), kit.dp(10));
        bootState.setLineSpacing(0f, 1.15f);
        bootState.setSingleLine(false);
        bootState.setHorizontallyScrolling(false);
        LinearLayout.LayoutParams bootStateParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        bootStateParams.topMargin = kit.dp(12);
        bootState.setLayoutParams(bootStateParams);
        bootBody.addView(bootState);

        TextView patchBoot = kit.primaryButton(getString(R.string.action_patch_boot),
                this::pickBootImage);
        LinearLayout.LayoutParams patchParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        patchParams.topMargin = kit.dp(14);
        patchBoot.setLayoutParams(patchParams);
        patchBoot.setEnabled(!bootPatchBusy);
        patchBoot.setAlpha(bootPatchBusy ? 0.55f : 1f);
        bootBody.addView(patchBoot);
        content.addView(bootCard);
        kit.animateItemIn(bootCard, 1);

        int order = 2;
        if (lastStatus != null) {
            LinearLayout memoryCard = kit.card();
            LinearLayout memoryBody = kit.cardBody(memoryCard,
                    getString(R.string.card_memory));
            addUsage(memoryBody, getString(R.string.label_arena),
                    lastStatus.number("arena_available"), lastStatus.number("arena_size"));
            addUsage(memoryBody, getString(R.string.label_xox_pool),
                    lastStatus.number("xox_pool_available"), lastStatus.number("xox_pool_size"));
            addUsage(memoryBody, getString(R.string.label_module_heap),
                    lastStatus.number("heap_available"), lastStatus.number("heap_size"));
            content.addView(memoryCard);
            kit.animateItemIn(memoryCard, order++);
        }

        if (saActive) {
            return;
        }

        LinearLayout channelCard = kit.card();
        LinearLayout channelBody = kit.cardBody(channelCard,
                getString(R.string.card_channel));
        kit.statusRow(channelBody, getString(R.string.label_root),
                kit.chip(getString(rootUid.isEmpty()
                                ? R.string.value_denied : R.string.value_granted),
                        rootUid.isEmpty() ? Ui.ERR : Ui.OK,
                        rootUid.isEmpty() ? Ui.ERR_BG : Ui.OK_BG));
        kit.statusRow(channelBody, getString(R.string.label_bridge),
                kit.chip(getString(bridgeDeployed
                                ? R.string.value_deployed : R.string.value_missing),
                        bridgeDeployed ? Ui.OK : Ui.TEXT,
                        bridgeDeployed ? Ui.OK_BG : Ui.WARN_BG));
        if (!lastAction.isEmpty()) {
            TextView action = kit.text(lastAction, 11.5f, Ui.MUTED);
            action.setBackground(kit.rounded(Ui.CARD_HIGH, 10));
            action.setPadding(kit.dp(10), kit.dp(8), kit.dp(10), kit.dp(8));
            action.setLineSpacing(0f, 1.1f);
            action.setSingleLine(false);
            LinearLayout.LayoutParams actionParams = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            actionParams.topMargin = kit.dp(10);
            action.setLayoutParams(actionParams);
            channelBody.addView(action);
        }
        channelBody.addView(kit.divider());
        LinearLayout actions = kit.horizontal();
        LinearLayout.LayoutParams actionParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        actionParams.topMargin = kit.dp(4);
        actions.setLayoutParams(actionParams);
        actions.addView(kit.tonalButton(getString(R.string.action_deploy),
                this::deployBridge));
        LinearLayout.LayoutParams gapParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        gapParams.leftMargin = kit.dp(8);
        TextView refresh = kit.textButton(getString(R.string.action_refresh),
                this::refresh);
        refresh.setLayoutParams(gapParams);
        actions.addView(refresh);
        channelBody.addView(actions);
        content.addView(channelCard);
        kit.animateItemIn(channelCard, order);
    }

    private void addUsage(LinearLayout parent, String label, long available, long total) {
        long used = Math.max(0, total - available);
        kit.row(parent, label, mib(used) + " / " + mib(total), Ui.TEXT);
        parent.addView(kit.bar(used, total));
    }

    // ---------------------------------------------------------------- Modules

    private void renderModules() {
        LinearLayout content = modulesContent;
        content.removeAllViews();

        int stored = store.count();
        LinearLayout toolbar = kit.card();
        LinearLayout body = kit.cardBody(toolbar, null);
        body.addView(kit.title(getString(R.string.stored_modules, stored), 14.5f));
        if (stored > 0) {
            LinearLayout actions = kit.horizontal();
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            params.topMargin = kit.dp(8);
            actions.setLayoutParams(params);
            actions.addView(kit.textButton(getString(R.string.action_restore),
                    this::restoreAll));
            body.addView(actions);
        }
        content.addView(toolbar);
        kit.animateItemIn(toolbar, 0);

        int order = 1;
        if (lastError != null) {
            LinearLayout error = kit.card();
            LinearLayout errorBody = kit.cardBody(error, getString(R.string.state_error));
            errorBody.addView(kit.text(lastError, 13.5f, Ui.ERR));
            content.addView(error);
            kit.animateItemIn(error, order++);
        } else if (lastModules.isEmpty()) {
            LinearLayout empty = kit.card();
            LinearLayout emptyBody = kit.cardBody(empty, null);
            emptyBody.addView(kit.text(getString(R.string.modules_empty), 14f, Ui.MUTED));
            content.addView(empty);
            kit.animateItemIn(empty, order++);
        } else {
            for (AgeBridge.Module module : lastModules) {
                LinearLayout card = kit.card();
                LinearLayout body2 = kit.cardBody(card, null);

                LinearLayout head = kit.horizontal();
                head.addView(kit.title(module.name, 15.5f), new LinearLayout.LayoutParams(0,
                        LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
                head.addView(kit.chip(module.stateLabel(),
                        module.running() ? Ui.OK : Ui.WARN,
                        module.running() ? Ui.OK_BG : Ui.WARN_BG));
                body2.addView(head);

                LinearLayout footer = kit.horizontal();
                LinearLayout.LayoutParams footerParams = new LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT);
                footerParams.topMargin = kit.dp(8);
                footer.setLayoutParams(footerParams);
                footer.addView(kit.mono("#" + module.id, 12.5f, Ui.MUTED),
                        new LinearLayout.LayoutParams(0,
                                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
                footer.addView(kit.textButton(getString(R.string.action_uninstall),
                        () -> unloadModule(module)));
                body2.addView(footer);
                content.addView(card);
                kit.animateItemIn(card, order++);
            }
        }
        renderCatalog(content, order);
    }

    private void ensureCatalogLoaded() {
        if (catalogRequested) {
            return;
        }
        catalogRequested = true;
        requestCatalog();
    }

    private void toggleCatalog() {
        if (catalogAnimating || catalogDetails == null) {
            return;
        }
        if (catalogExpanded) {
            catalogAnimating = true;
            kit.animateCollapse(catalogDetails, () -> {
                catalogAnimating = false;
                catalogExpanded = false;
                catalogDetails.setVisibility(View.GONE);
                if (catalogToggle != null) {
                    catalogToggle.setText(R.string.action_expand);
                }
            });
            return;
        }
        catalogExpanded = true;
        if (catalogToggle != null) {
            catalogToggle.setText(R.string.action_collapse);
        }
        ensureCatalogLoaded();
        populateCatalogDetails(catalogDetails);
        catalogDetails.setVisibility(View.VISIBLE);
        catalogDetails.setAlpha(1f);
        catalogDetails.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        catalogAnimating = true;
        catalogDetails.post(() -> kit.animateExpand(catalogDetails, () -> {
            catalogAnimating = false;
            catalogDetails.setAlpha(1f);
        }));
    }

    private void retryCatalog() {
        catalogRequested = true;
        requestCatalog();
        if (catalogExpanded && catalogDetails != null) {
            populateCatalogDetails(catalogDetails);
        }
    }

    private void requestCatalog() {
        catalogLoading = true;
        catalogError = null;
        catalogWorker.execute(() -> {
            try {
                List<ModuleCatalog.Entry> entries = ModuleCatalog.fetch();
                ui.post(() -> {
                    catalogEntries = entries;
                    catalogLoading = false;
                    catalogError = null;
                    refreshCatalogDetails();
                });
            } catch (IOException | RuntimeException error) {
                String message = error.getMessage();
                final String finalMessage = message == null
                        ? error.toString() : message;
                ui.post(() -> {
                    catalogLoading = false;
                    catalogError = finalMessage;
                    refreshCatalogDetails();
                });
            }
        });
    }

    private void refreshCatalogDetails() {
        if (currentTab == 1 && catalogExpanded && catalogDetails != null) {
            populateCatalogDetails(catalogDetails);
        }
    }

    private void populateCatalogDetails(LinearLayout details) {
        details.removeAllViews();
        if (catalogLoading && catalogEntries.isEmpty()) {
            details.addView(kit.text(getString(R.string.open_source_modules_loading),
                    13f, Ui.MUTED));
        } else if (catalogError != null && catalogEntries.isEmpty()) {
            details.addView(kit.text(
                    getString(R.string.open_source_modules_failed, catalogError),
                    13f, Ui.ERR));
            LinearLayout actions = kit.horizontal();
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            params.topMargin = kit.dp(8);
            actions.setLayoutParams(params);
            actions.addView(kit.textButton(
                    getString(R.string.action_refresh_catalog), this::retryCatalog));
            details.addView(actions);
        } else if (catalogEntries.isEmpty()) {
            details.addView(kit.text(getString(R.string.open_source_modules_empty),
                    13f, Ui.MUTED));
        } else {
            int index = 0;
            for (ModuleCatalog.Entry entry : catalogEntries) {
                if (index > 0) {
                    details.addView(kit.divider());
                }
                LinearLayout item = kit.vertical();
                LinearLayout.LayoutParams itemParams = new LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT);
                item.setLayoutParams(itemParams);

                LinearLayout head = kit.horizontal();
                head.addView(kit.title(entry.displayTitle(), 14.5f),
                        new LinearLayout.LayoutParams(0,
                                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
                if (!entry.version.isEmpty()) {
                    head.addView(kit.chip("v" + entry.version,
                            Ui.PRIMARY, 0xFF2A2440));
                }
                item.addView(head);

                if (!entry.description.isEmpty()) {
                    TextView description = kit.text(entry.description, 12f, Ui.MUTED);
                    description.setLineSpacing(0f, 1.1f);
                    LinearLayout.LayoutParams descParams = new LinearLayout.LayoutParams(
                            LinearLayout.LayoutParams.MATCH_PARENT,
                            LinearLayout.LayoutParams.WRAP_CONTENT);
                    descParams.topMargin = kit.dp(4);
                    description.setLayoutParams(descParams);
                    item.addView(description);
                }

                LinearLayout footer = kit.horizontal();
                LinearLayout.LayoutParams footerParams = new LinearLayout.LayoutParams(
                        LinearLayout.LayoutParams.MATCH_PARENT,
                        LinearLayout.LayoutParams.WRAP_CONTENT);
                footerParams.topMargin = kit.dp(6);
                footer.setLayoutParams(footerParams);
                footer.addView(kit.mono(entry.name, 11.5f, Ui.MUTED),
                        new LinearLayout.LayoutParams(0,
                                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
                boolean busy = entry.id.equals(catalogInstalling);
                TextView install = kit.tonalButton(getString(busy
                                ? R.string.installing_module
                                : R.string.action_install_module),
                        () -> installCatalogModule(entry));
                install.setEnabled(!busy);
                install.setAlpha(busy ? 0.5f : 1f);
                footer.addView(install);
                item.addView(footer);
                details.addView(item);
                index++;
            }
            LinearLayout actions = kit.horizontal();
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            params.topMargin = kit.dp(8);
            actions.setLayoutParams(params);
            actions.addView(kit.textButton(
                    getString(R.string.action_refresh_catalog), this::retryCatalog));
            details.addView(actions);
        }
    }

    private void renderCatalog(LinearLayout content, int order) {
        LinearLayout card = kit.card();
        LinearLayout body = kit.cardBody(card, null);
        LinearLayout header = kit.horizontal();
        header.addView(kit.title(getString(R.string.card_open_source_modules), 14.5f),
                new LinearLayout.LayoutParams(0,
                        LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        catalogToggle = kit.text(getString(catalogExpanded
                        ? R.string.action_collapse
                        : R.string.action_expand), 12.5f, Ui.PRIMARY);
        header.addView(catalogToggle);
        header.setMinimumHeight(kit.dp(28));
        header.setClickable(true);
        header.setOnClickListener(v -> toggleCatalog());
        kit.pressable(header);
        body.addView(header);

        catalogDetails = kit.vertical();
        catalogDetails.setPadding(0, kit.dp(10), 0, 0);
        catalogDetails.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT));
        if (catalogExpanded) {
            populateCatalogDetails(catalogDetails);
            catalogDetails.setVisibility(View.VISIBLE);
        } else {
            catalogDetails.setVisibility(View.GONE);
        }
        body.addView(catalogDetails);
        content.addView(card);
        kit.animateItemIn(card, order);
    }

    private void installCatalogModule(ModuleCatalog.Entry entry) {
        if (catalogInstalling != null) {
            return;
        }
        catalogInstalling = entry.id;
        if (catalogExpanded && catalogDetails != null) {
            populateCatalogDetails(catalogDetails);
        } else {
            modulesDirty = true;
            renderCurrentPage();
        }
        worker.execute(() -> {
            String safe = entry.id.replaceAll("[^A-Za-z0-9._-]", "_");
            File cached = new File(getCacheDir(), "catalog_" + safe + ".xox");
            try {
                ModuleCatalog.download(entry, cached);
                String result = bridge.load(cached);
                long id = AgeBridge.moduleIdFrom(result);
                String name = entry.name;
                if (id != 0L) {
                    for (AgeBridge.Module module : bridge.modules()) {
                        if (module.id == id) {
                            name = module.name;
                            break;
                        }
                    }
                }
                store.save(cached, name);
                lastAction = result;
                ui.post(() -> {
                    catalogInstalling = null;
                    afterAction();
                });
            } catch (IOException | RuntimeException error) {
                String message = error.getMessage();
                final String finalMessage = message == null
                        ? error.toString() : message;
                ui.post(() -> {
                    catalogInstalling = null;
                    lastError = finalMessage;
                    modulesDirty = true;
                    renderCurrentPage();
                    Toast.makeText(this,
                            getString(R.string.upload_failed) + ": " + finalMessage,
                            Toast.LENGTH_LONG).show();
                });
            } finally {
                //noinspection ResultOfMethodCallIgnored
                cached.delete();
            }
        });
    }

    // ---------------------------------------------------------------- API

    private void renderApis() {
        LinearLayout content = apiContent;
        content.removeAllViews();

        int[] nativeStates = nativeStates();
        int[] xoxStates = xoxStates();

        content.addView(apiSummary(getString(R.string.api_native), nativeStates, 1));
        content.addView(apiSummary(getString(R.string.api_xox), xoxStates, 2));
        content.addView(moduleApis(0));

        LinearLayout exportCard = kit.card();
        LinearLayout exportBody = kit.cardBody(exportCard, null);
        exportBody.addView(kit.tonalButton(getString(R.string.action_export),
                this::exportApiDoc));
        content.addView(exportCard);
        kit.animateItemIn(exportCard, 4);

        LinearLayout listCard = kit.card();
        LinearLayout listBody = kit.cardBody(listCard, getString(R.string.api_native));
        for (int index = 0; index < NATIVE_OPCODES.length; index++) {
            kit.statusRow(listBody, NATIVE_OPCODES[index], stateChip(nativeStates[index]));
        }
        content.addView(listCard);
        kit.animateItemIn(listCard, 5);
    }

    private int[] nativeStates() {
        int[] states = new int[NATIVE_OPCODES.length];
        boolean connected = lastStatus != null;
        for (int index = 0; index < states.length; index++) {
            if (!connected) {
                states[index] = STATE_ERROR;
            } else {
                states[index] = index < NATIVE_VERIFIED ? STATE_OK : STATE_OFF;
            }
        }
        return states;
    }

    private int[] xoxStates() {
        int[] states = new int[XOX_API_TOTAL];
        for (int index = 0; index < states.length; index++) {
            states[index] = lastStatus != null ? STATE_OK : STATE_ERROR;
        }
        if (lastStatus == null) {
            return states;
        }
        // Mark items that require a kernel profile as unavailable when it is not installed.
        int cursor = 0;
        for (String[] group : XOX_GROUPS) {
            for (int member = 1; member < group.length; member++) {
                String name = group[member];
                for (String needs : XOX_NEEDS_PROFILE) {
                    if (needs.equals(name) && cursor < states.length) {
                        states[cursor] = STATE_OFF;
                    }
                }
                cursor++;
            }
        }
        return states;
    }

    private View apiSummary(String label, int[] states, int order) {
        int ok = 0;
        int off = 0;
        int error = 0;
        for (int state : states) {
            if (state == STATE_OK) {
                ok++;
            } else if (state == STATE_OFF) {
                off++;
            } else {
                error++;
            }
        }
        LinearLayout card = kit.card();
        LinearLayout body = kit.cardBody(card, null);
        body.addView(kit.title(getString(R.string.api_count, label, states.length), 15.5f));

        LinearLayout chips = kit.horizontal();
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = kit.dp(10);
        chips.setLayoutParams(params);
        chips.addView(stateChip(STATE_OK, getString(R.string.state_effective) + " " + ok));
        LinearLayout.LayoutParams gap = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        gap.leftMargin = kit.dp(8);
        TextView offChip = stateChip(STATE_OFF,
                getString(R.string.state_inactive) + " " + off);
        offChip.setLayoutParams(gap);
        chips.addView(offChip);
        LinearLayout.LayoutParams gap2 = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        gap2.leftMargin = kit.dp(8);
        TextView errChip = stateChip(STATE_ERROR,
                getString(R.string.state_error) + " " + error);
        errChip.setLayoutParams(gap2);
        chips.addView(errChip);
        body.addView(chips);
        kit.animateItemIn(card, order);
        return card;
    }

    private View moduleApis(int order) {
        LinearLayout card = kit.card();
        LinearLayout body = kit.cardBody(card, null);
        body.addView(kit.title(getString(R.string.api_count,
                getString(R.string.api_provided), lastServices.size()), 15.5f));
        if (lastServices.isEmpty()) {
            body.addView(kit.text(getString(R.string.api_none), 13f, Ui.MUTED));
            kit.animateItemIn(card, order);
            return card;
        }
        for (AgeBridge.Service service : lastServices) {
            LinearLayout line = kit.vertical();
            LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.MATCH_PARENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT);
            params.topMargin = kit.dp(10);
            line.setLayoutParams(params);

            LinearLayout header = kit.horizontal();
            header.addView(kit.title(TextUtils.isEmpty(service.name)
                    ? shortUuid(service.uuid) : service.name, 14f),
                    new LinearLayout.LayoutParams(0,
                            LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
            header.addView(kit.chip(providerName(service.provider),
                    providerRunning(service.provider) ? Ui.OK : Ui.WARN,
                    providerRunning(service.provider) ? Ui.OK_BG : Ui.WARN_BG));
            line.addView(header);

            if (!TextUtils.isEmpty(service.description)) {
                line.addView(kit.text(service.description, 12.5f, Ui.MUTED));
            }
            line.addView(kit.mono(shortUuid(service.uuid) + " · v"
                            + ((service.version >> 16) & 0xFFFF) + " · "
                            + service.methods + " methods", 11.5f, Ui.MUTED));
            body.addView(line);
        }
        kit.animateItemIn(card, order);
        return card;
    }

    private TextView stateChip(int state) {
        return stateChip(state, stateLabel(state));
    }

    private TextView stateChip(int state, String label) {
        switch (state) {
            case STATE_OK:
                return kit.chip(label, Ui.OK, Ui.OK_BG);
            case STATE_OFF:
                return kit.chip(label, Ui.WARN, Ui.WARN_BG);
            default:
                return kit.chip(label, Ui.ERR, Ui.ERR_BG);
        }
    }

    private String stateLabel(int state) {
        switch (state) {
            case STATE_OK:
                return getString(R.string.state_effective);
            case STATE_OFF:
                return getString(R.string.state_inactive);
            default:
                return getString(R.string.state_error);
        }
    }

    private String shortUuid(String uuid) {
        return uuid == null ? "" : (uuid.length() > 8 ? uuid.substring(0, 8) : uuid);
    }

    private String providerName(long moduleId) {
        for (AgeBridge.Module module : lastModules) {
            if (module.id == moduleId) {
                return module.name;
            }
        }
        return "#" + moduleId;
    }

    private boolean providerRunning(long moduleId) {
        for (AgeBridge.Module module : lastModules) {
            if (module.id == moduleId) {
                return module.running();
            }
        }
        return false;
    }

    // ---------------------------------------------------------------- Export

    private void exportApiDoc() {
        String markdown = buildApiDoc();
        File dir = store.exportDir();
        File target = new File(dir, "age-api.md");
        try (OutputStream output = new FileOutputStream(target)) {
            output.write(markdown.getBytes(StandardCharsets.UTF_8));
        } catch (IOException error) {
            Toast.makeText(this, error.getMessage(), Toast.LENGTH_LONG).show();
            return;
        }
        Toast.makeText(this, getString(R.string.export_done, target.getAbsolutePath()),
                Toast.LENGTH_LONG).show();
    }

    private String buildApiDoc() {
        StringBuilder doc = new StringBuilder();
        doc.append("# AGE API\n\n");
        if (lastStatus != null) {
            doc.append("- ABI: ").append(abiLabel((int) lastStatus.number("abi")))
                    .append('\n');
            doc.append("- boot generation: g")
                    .append(lastStatus.number("generation")).append('\n');
            doc.append("- resident CPU: 0x")
                    .append(Long.toHexString(lastStatus.number("mpidr"))).append('\n');
            doc.append("- loaded modules: ")
                    .append(lastStatus.number("modules")).append('\n');
        } else {
            doc.append("- AGE not connected\n");
        }
        doc.append('\n');

        int[] nativeStates = nativeStates();
        doc.append("## ").append(getString(R.string.api_native))
                .append(" (").append(NATIVE_OPCODES.length).append(")\n\n");
        doc.append("| opcode | state |\n|---|---|\n");
        for (int index = 0; index < NATIVE_OPCODES.length; index++) {
            doc.append("| ").append(NATIVE_OPCODES[index]).append(" | ")
                    .append(stateLabel(nativeStates[index])).append(" |\n");
        }
        doc.append('\n');

        int[] xoxStates = xoxStates();
        doc.append("## ").append(getString(R.string.api_xox))
                .append(" (").append(XOX_API_TOTAL).append(")\n\n");
        int cursor = 0;
        for (String[] group : XOX_GROUPS) {
            doc.append("### ").append(group[0]).append("\n\n");
            for (int member = 1; member < group.length; member++) {
                String state = cursor < xoxStates.length
                        ? stateLabel(xoxStates[cursor]) : "";
                doc.append("- `").append(group[member]).append("` — ")
                        .append(state).append('\n');
                cursor++;
            }
            doc.append('\n');
        }

        doc.append("## ").append(getString(R.string.api_provided))
                .append(" (").append(lastServices.size()).append(")\n\n");
        if (lastServices.isEmpty()) {
            doc.append(getString(R.string.api_none)).append("\n");
        }
        for (AgeBridge.Service service : lastServices) {
            doc.append("### ").append(TextUtils.isEmpty(service.name)
                    ? service.uuid : service.name).append("\n\n");
            doc.append("- uuid: `").append(service.uuid).append("`\n");
            doc.append("- provider: ").append(providerName(service.provider))
                    .append(" (#").append(service.provider).append(")\n");
            doc.append("- interface version: v")
                    .append((service.version >> 16) & 0xFFFF).append('\n');
            doc.append("- methods: ").append(service.methods).append('\n');
            if (!TextUtils.isEmpty(service.description)) {
                doc.append("- description: ").append(service.description).append('\n');
            }
            doc.append('\n');
        }
        return doc.toString();
    }

    // ---------------------------------------------------------------- Actions

    private void pickBootImage() {
        if (bootPatchBusy) {
            return;
        }
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        startActivityForResult(intent, REQUEST_PICK_BOOT);
    }

    private void patchBoot(Uri uri) {
        bootPatchBusy = true;
        bootPatchFailed = false;
        bootPatchStatus = getString(R.string.bootpatch_working);
        homeDirty = true;
        renderCurrentPage();
        worker.execute(() -> {
            File input = new File(getCacheDir(), "boot_input.img");
            File output = new File(getCacheDir(), "age_boot_output.img");
            String error = null;
            String savedPath = null;
            try {
                bridge.copyFromUri(uri, input);
                BootPatcher.patch(input, output);
                savedPath = saveBootOutput(output);
            } catch (IOException | RuntimeException | LinkageError exception) {
                String message = exception.getMessage();
                error = message == null ? exception.toString() : message;
            } finally {
                //noinspection ResultOfMethodCallIgnored
                input.delete();
                //noinspection ResultOfMethodCallIgnored
                output.delete();
            }
            final String finalError = error;
            final String finalSaved = savedPath;
            ui.post(() -> {
                bootPatchBusy = false;
                if (finalError != null) {
                    bootPatchFailed = true;
                    bootPatchStatus = getString(R.string.bootpatch_failed, finalError);
                } else {
                    bootPatchFailed = false;
                    bootPatchStatus = getString(R.string.bootpatch_done, finalSaved);
                }
                Toast.makeText(this, bootPatchStatus, Toast.LENGTH_LONG).show();
                homeDirty = true;
                renderCurrentPage();
            });
        });
    }

    private String saveBootOutput(File source) throws IOException {
        String stamp = new SimpleDateFormat("yyyyMMdd_HHmmss_SSS", Locale.US)
                .format(new Date());
        String displayName = "age_boot_" + stamp + ".img";
        ContentValues values = new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME, displayName);
        values.put(MediaStore.MediaColumns.MIME_TYPE, "application/octet-stream");
        values.put(MediaStore.MediaColumns.RELATIVE_PATH,
                Environment.DIRECTORY_DOWNLOADS);
        values.put(MediaStore.MediaColumns.IS_PENDING, 1);

        ContentResolver resolver = getContentResolver();
        Uri target = resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI,
                values);
        if (target == null) {
            throw new IOException("无法创建 Downloads 输出文件");
        }
        boolean completed = false;
        try (InputStream input = new FileInputStream(source);
             OutputStream output = resolver.openOutputStream(target, "w")) {
            if (output == null) {
                throw new IOException("无法写入 Downloads 输出文件");
            }
            byte[] buffer = new byte[256 * 1024];
            int read;
            while ((read = input.read(buffer)) > 0) {
                output.write(buffer, 0, read);
            }
            completed = true;
        } catch (IOException exception) {
            resolver.delete(target, null, null);
            throw exception;
        } finally {
            if (completed) {
                ContentValues done = new ContentValues();
                done.put(MediaStore.MediaColumns.IS_PENDING, 0);
                resolver.update(target, done, null, null);
            }
        }
        return Environment.DIRECTORY_DOWNLOADS + "/" + displayName;
    }

    private void pickModule() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        startActivityForResult(intent, REQUEST_PICK_MODULE);
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (resultCode != RESULT_OK || data == null || data.getData() == null) {
            return;
        }
        Uri uri = data.getData();
        if (requestCode == REQUEST_PICK_BOOT) {
            patchBoot(uri);
            return;
        }
        if (requestCode != REQUEST_PICK_MODULE) {
            return;
        }
        worker.execute(() -> {
            File cached = new File(getCacheDir(), "picked.xox");
            try {
                bridge.copyFromUri(uri, cached);
                String result = bridge.load(cached);
                long id = AgeBridge.moduleIdFrom(result);
                String name = "module-" + id;
                for (AgeBridge.Module module : bridge.modules()) {
                    if (module.id == id) {
                        name = module.name;
                        break;
                    }
                }
                store.save(cached, name);
                lastAction = result;
                afterAction();
            } catch (IOException error) {
                fail(getString(R.string.upload_failed), error);
            } finally {
                //noinspection ResultOfMethodCallIgnored
                cached.delete();
            }
        });
    }

    private void unloadModule(AgeBridge.Module module) {
        worker.execute(() -> {
            try {
                bridge.unload(module.id);
                for (ModuleStore.Entry entry : store.list()) {
                    if (entry.displayName.equals(module.name)) {
                        store.remove(entry.displayName, entry.file);
                    }
                }
                lastAction = "unloaded #" + module.id;
                afterAction();
            } catch (IOException error) {
                fail(getString(R.string.uninstall_failed), error);
            }
        });
    }

    private void deployBridge() {
        worker.execute(() -> {
            try {
                bridge.deploy();
                lastAction = "bridge deployed";
                rootUid = bridge.readIdentity();
                lastError = null;
                afterAction();
            } catch (IOException error) {
                fail(getString(R.string.deploy_failed), error);
            }
        });
    }

    private void restoreAll() {
        worker.execute(() -> {
            List<ModuleStore.Entry> entries = store.list();
            int loaded = 0;
            for (ModuleStore.Entry entry : entries) {
                try {
                    bridge.load(entry.file);
                    loaded++;
                } catch (IOException ignored) {
                    // Already running (EEXIST) or corrupted image: skip and continue.
                }
            }
            lastAction = "restored " + loaded + "/" + entries.size();
            afterAction();
        });
    }

    /** Reload locally stored modules after AGE enters a new boot generation. */
    private void autoRestore(AgeBridge.Status status) {
        if (status == null || restoring) {
            return;
        }
        long generation = status.number("generation");
        if (generation == prefs.getLong(PREF_RESTORED_GENERATION, -1L)) {
            return;
        }
        List<ModuleStore.Entry> entries = store.list();
        if (entries.isEmpty()) {
            prefs.edit().putLong(PREF_RESTORED_GENERATION, generation).apply();
            return;
        }
        restoring = true;
        worker.execute(() -> {
            int loaded = 0;
            for (ModuleStore.Entry entry : entries) {
                try {
                    bridge.load(entry.file);
                    loaded++;
                } catch (IOException ignored) {
                    // Skip entries that fail to load.
                }
            }
            prefs.edit().putLong(PREF_RESTORED_GENERATION, generation).apply();
            restoring = false;
            final int done = loaded;
            ui.post(() -> {
                lastAction = "auto restored " + done + "/" + entries.size();
                afterAction();
            });
        });
    }

    private void afterAction() {
        boolean deployed = bridge.deployed();
        String[] statusErr = new String[1];
        AgeBridge.Status status = tryStatus(statusErr);
        List<AgeBridge.Module> modules = status != null ? tryModules() : new ArrayList<>();
        List<AgeBridge.Service> services = status != null ? tryServices() : new ArrayList<>();
        ui.post(() -> {
            bridgeDeployed = deployed;
            apply(status, modules, services, status != null ? null
                    : (statusErr[0] != null && !statusErr[0].isEmpty()
                            ? statusErr[0] : getString(R.string.not_connected)));
            Toast.makeText(this, lastAction, Toast.LENGTH_SHORT).show();
        });
    }

    private void refresh() {
        worker.execute(() -> {
            String[] statusErr = new String[1];
            AgeBridge.Status status = null;
            String identity = "";
            boolean deployed = false;
            bridge.resetSa();
            bridge.setModeAuto();
            try {
                status = bridge.saStatus();
            } catch (IOException saError) {
                statusErr[0] = saError.getMessage();
            }
            if (status == null) {
                identity = bridge.readIdentity();
                deployed = !identity.isEmpty() && bridge.deployed();
                if (!identity.isEmpty()) {
                    if (!deployed) {
                        try {
                            bridge.deploy();
                            deployed = bridge.deployed();
                        } catch (IOException error) {
                            statusErr[0] = error.getMessage();
                        }
                    }
                    if (deployed) {
                        bridge.setModeFromStatus("LKM");
                        status = tryStatus(statusErr);
                        if (status == null && !bridge.ringMapLoaded()
                                && bridge.tryEnsureRingMap()) {
                            bridge.setModeFromStatus("LKM");
                            status = tryStatus(statusErr);
                        }
                    }
                } else if (statusErr[0] == null || statusErr[0].isEmpty()) {
                    statusErr[0] = getString(R.string.root_denied);
                }
            }
            final boolean usedSa = status != null
                    && "SA".equals(status.values.get("mode"));
            if (status != null) {
                if (usedSa) {
                    bridge.useSaMode();
                } else {
                    bridge.setModeFromStatus(status.values.get("mode"));
                }
            }
            List<AgeBridge.Module> modules = status != null ? tryModules() : new ArrayList<>();
            List<AgeBridge.Service> services = status != null ? tryServices() : new ArrayList<>();
            final boolean finalDeployed = deployed;
            final AgeBridge.Status finalStatus = status;
            final String finalErr = statusErr[0];
            final String finalIdentity = identity;
            ui.post(() -> {
                rootUid = finalIdentity;
                bridgeDeployed = finalDeployed;
                saActive = usedSa;
                apply(finalStatus, modules, services, finalStatus != null ? null
                        : (finalErr != null && !finalErr.isEmpty()
                                ? finalErr : getString(R.string.not_connected)));
                autoRestore(finalStatus);
            });
        });
    }

    private AgeBridge.Status tryStatus(String[] errorOut) {
        try {
            return bridge.status();
        } catch (IOException error) {
            if (errorOut != null && errorOut.length > 0) {
                errorOut[0] = error.getMessage();
            }
            return null;
        }
    }

    private List<AgeBridge.Module> tryModules() {
        try {
            return bridge.modules();
        } catch (IOException error) {
            return new ArrayList<>();
        }
    }

    private List<AgeBridge.Service> tryServices() {
        try {
            return bridge.services();
        } catch (IOException error) {
            return new ArrayList<>();
        }
    }

    private void apply(AgeBridge.Status status, List<AgeBridge.Module> modules,
                       List<AgeBridge.Service> services, String fallbackError) {
        lastStatus = status;
        lastModules = modules;
        lastServices = services;
        lastError = status != null ? null : fallbackError;
        invalidatePages();
        renderCurrentPage();
    }

    private void fail(String what, IOException error) {
        String message = error.getMessage() == null ? error.toString() : error.getMessage();
        ui.post(() -> {
            lastError = message;
            invalidatePages();
            renderCurrentPage();
            Toast.makeText(this, what + ": " + message, Toast.LENGTH_LONG).show();
        });
    }

    // ---------------------------------------------------------------- Formatting

    private static String abiLabel(int abi) {
        return ((abi >> 16) & 0xFFFF) + "." + (abi & 0xFFFF);
    }

    private static String mib(long bytes) {
        if (bytes >= 1024L * 1024L) {
            return String.format(java.util.Locale.US, "%.1f MiB", bytes / (1024.0 * 1024.0));
        }
        if (bytes >= 1024L) {
            return String.format(java.util.Locale.US, "%.1f KiB", bytes / 1024.0);
        }
        return bytes + " B";
    }
}
