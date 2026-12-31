package dev.age.controller;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.animation.Interpolator;
import android.view.animation.PathInterpolator;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.io.File;

/**
 * Material 3 dark baseline palette with a few hand-drawn icons.
 *
 * This APK is built without Gradle and cannot depend on Material Components,
 * so cards, pills, progress bars and icons are drawn with GradientDrawable /
 * Canvas. Colors follow the M3 dark baseline so the look stays close to the
 * KernelSU manager.
 */
final class Ui {
    static final int BG = 0xFF0E0F13;
    static final int CARD = 0xFF191A21;
    static final int CARD_HIGH = 0xFF232530;
    static final int PRIMARY = 0xFFD6C8FF;
    static final int ON_PRIMARY = 0xFF2D1B5B;
    static final int PRIMARY_BG = 0xFF5848A8;
    static final int ON_PRIMARY_BG = 0xFFF0E9FF;
    static final int TEXT = 0xFFF1EFF7;
    static final int MUTED = 0xFFA7A4B6;
    static final int OUTLINE = 0xFF323441;
    static final int CARD_STROKE = 0xFF2A2C38;

    static final int OK = 0xFF8CE7A2;
    static final int OK_BG = 0xFF163322;
    static final int WARN = 0xFFE8D9A8;
    static final int WARN_BG = 0xFF332E22;
    static final int ERR = 0xFFFFB4AB;
    static final int ERR_BG = 0xFF3D1C1C;

    private final Context context;
    private final Typeface sans;
    private final Typeface sansMedium;
    private final Typeface sansBold;
    private final Typeface mono;

    /** M3 emphasized decelerate for enter and press-release motion. */
    private static final Interpolator EMPHASIZED =
            new PathInterpolator(0.05f, 0.7f, 0.1f, 1f);
    /** Faster front-loaded curve for press feedback. */
    private static final Interpolator PRESS =
            new PathInterpolator(0.3f, 0f, 0.8f, 0.15f);

    Ui(Context context) {
        this.context = context;
        Typeface regular = null;
        // Some ROMs replace the default sans-serif font with a serif face; load the AOSP sans font directly for consistent typography.
        File noto = new File("/system/fonts/NotoSansCJK-Regular.ttc");
        if (noto.canRead()) {
            try {
                regular = Typeface.createFromFile(noto);
            } catch (RuntimeException ignored) {
                // Keep fallback.
            }
        }
        if (regular == null) {
            regular = Typeface.create("sans-serif", Typeface.NORMAL);
        }
        this.sans = regular;
        this.sansMedium = Typeface.create(regular, Typeface.BOLD);
        this.sansBold = Typeface.create(regular, Typeface.BOLD);

        Typeface monoTypeface = null;
        File monoFile = new File("/system/fonts/DroidSansMono.ttf");
        if (monoFile.canRead()) {
            try {
                monoTypeface = Typeface.createFromFile(monoFile);
            } catch (RuntimeException ignored) {
                // Keep fallback.
            }
        }
        this.mono = monoTypeface != null
                ? monoTypeface
                : Typeface.create(Typeface.MONOSPACE, Typeface.NORMAL);
    }

    int dp(float value) {
        return Math.round(value * context.getResources().getDisplayMetrics().density);
    }

    TextView text(String value, float sizeSp, int color) {
        TextView view = new TextView(context);
        view.setText(value);
        view.setTextSize(sizeSp);
        view.setTextColor(color);
        view.setIncludeFontPadding(false);
        view.setTypeface(sans);
        return view;
    }

    TextView mono(String value, float sizeSp, int color) {
        TextView view = text(value, sizeSp, color);
        view.setTypeface(mono);
        return view;
    }

    TextView title(String value, float sizeSp) {
        TextView view = text(value, sizeSp, TEXT);
        view.setTypeface(sansMedium);
        return view;
    }

    TextView bold(String value, float sizeSp, int color) {
        TextView view = text(value, sizeSp, color);
        view.setTypeface(sansBold);
        return view;
    }

    /** Status dot: a small colored circle for connection state. */
    View dot(int color, int sizeDp) {
        View dot = new View(context);
        dot.setBackground(shape(color, sizeDp / 2f));
        dot.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return dot;
    }

    LinearLayout vertical() {
        LinearLayout layout = new LinearLayout(context);
        layout.setOrientation(LinearLayout.VERTICAL);
        return layout;
    }

    LinearLayout horizontal() {
        LinearLayout layout = new LinearLayout(context);
        layout.setOrientation(LinearLayout.HORIZONTAL);
        layout.setGravity(Gravity.CENTER_VERTICAL);
        return layout;
    }

    private GradientDrawable shape(int color, float radiusDp) {
        return rounded(color, radiusDp, 0, 0f);
    }

    GradientDrawable rounded(int color, float radiusDp) {
        return rounded(color, radiusDp, 0, 0f);
    }

    GradientDrawable rounded(int color, float radiusDp,
                             int strokeColor, float strokeDp) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setColor(color);
        drawable.setCornerRadius(dp(radiusDp));
        if (strokeDp > 0f) {
            drawable.setStroke(Math.max(1, dp(strokeDp)), strokeColor);
        }
        return drawable;
    }

    /** M3 filled card: 20dp corners, surface container color + subtle outline. */
    LinearLayout card() {
        LinearLayout card = vertical();
        card.setBackground(rounded(CARD, 20, CARD_STROKE, 1));
        int pad = dp(18);
        card.setPadding(pad, dp(16), pad, dp(16));
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        params.bottomMargin = dp(14);
        card.setLayoutParams(params);
        return card;
    }

    /** Card heading row; returns the content container. */
    LinearLayout cardBody(LinearLayout card, String heading) {
        if (heading != null) {
            TextView label = text(heading, 12.5f, MUTED);
            label.setTypeface(sansMedium);
            label.setLetterSpacing(0.06f);
            card.addView(label);
        }
        LinearLayout body = vertical();
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        if (heading != null) {
            params.topMargin = dp(9);
        }
        body.setLayoutParams(params);
        card.addView(body);
        return body;
    }

    View row(LinearLayout parent, String label, String value, int valueColor) {
        LinearLayout line = horizontal();
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(8);
        line.setLayoutParams(params);

        line.addView(text(label, 13.5f, MUTED), new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        TextView val = mono(value, 13.5f, valueColor);
        val.setGravity(Gravity.END);
        line.addView(val);
        parent.addView(line);
        return line;
    }

    TextView chip(String value, int foreground, int background) {
        TextView chip = text(value, 11.5f, foreground);
        chip.setTypeface(sansMedium);
        chip.setBackground(rounded(background, 14));
        chip.setPadding(dp(10), dp(4), dp(10), dp(4));
        chip.setGravity(Gravity.CENTER);
        return chip;
    }

    View statusRow(LinearLayout parent, String label, TextView chip) {
        LinearLayout line = horizontal();
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        params.topMargin = dp(8);
        line.setLayoutParams(params);
        line.addView(text(label, 13.5f, MUTED), new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        line.addView(chip);
        parent.addView(line);
        return line;
    }

    View bar(long used, long total) {
        LinearLayout track = horizontal();
        track.setBackground(shape(OUTLINE, 3));
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(5));
        params.topMargin = dp(7);
        track.setLayoutParams(params);
        track.setWeightSum(1000f);

        double ratio = total > 0 ? Math.min(1.0, Math.max(0.0, (double) used / total)) : 0.0;
        int fill = (int) Math.round(ratio * 1000.0);
        if (used > 0 && fill == 0) {
            fill = 1;
        }
        View left = new View(context);
        left.setBackground(shape(PRIMARY, 3));
        track.addView(left, new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.MATCH_PARENT, fill));
        track.addView(new View(context), new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.MATCH_PARENT, Math.max(0, 1000 - fill)));
        return track;
    }

    /** Press scale + alpha release animation shared by clickable elements. */
    View pressable(View view) {
        view.setOnTouchListener((v, event) -> {
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    v.animate().scaleX(0.96f).scaleY(0.96f).alpha(0.85f)
                            .setDuration(90).setInterpolator(PRESS).start();
                    break;
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    v.animate().scaleX(1f).scaleY(1f).alpha(1f)
                            .setDuration(200).setInterpolator(EMPHASIZED).start();
                    break;
                default:
                    break;
            }
            return false;
        });
        return view;
    }

    /** Page enter: slight upward motion + fade in. */
    void animatePageIn(View page) {
        page.animate().cancel();
        page.setAlpha(0f);
        page.setTranslationY(dp(14));
        page.animate().alpha(1f).translationY(0f)
                .setDuration(220).setInterpolator(EMPHASIZED).start();
    }

    /** Stagger list item entrance so the whole page does not pop at once. */
    void animateItemIn(View item, int index) {
        item.animate().cancel();
        item.setAlpha(0f);
        item.setTranslationY(dp(10));
        item.animate().alpha(1f).translationY(0f)
                .setStartDelay(Math.min(index, 8) * 28L)
                .setDuration(200).setInterpolator(EMPHASIZED).start();
    }

    /** Expand a container from zero height to its measured height with a fade in. */
    void animateExpand(View view, Runnable endAction) {
        if (view == null) {
            if (endAction != null) endAction.run();
            return;
        }
        View parent = view.getParent() instanceof View ? (View) view.getParent() : null;
        int width = parent != null ? parent.getWidth() : view.getWidth();
        if (width <= 0) {
            if (endAction != null) endAction.run();
            return;
        }
        view.measure(
                View.MeasureSpec.makeMeasureSpec(width, View.MeasureSpec.EXACTLY),
                View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED));
        int targetHeight = view.getMeasuredHeight();
        ViewGroup.LayoutParams params = view.getLayoutParams();
        params.height = 0;
        view.setLayoutParams(params);
        view.setAlpha(0f);
        ValueAnimator animator = ValueAnimator.ofInt(0, targetHeight);
        animator.setDuration(260);
        animator.setInterpolator(EMPHASIZED);
        animator.addUpdateListener(animation -> {
            params.height = (Integer) animation.getAnimatedValue();
            view.setLayoutParams(params);
            view.setAlpha(animation.getAnimatedFraction());
        });
        animator.addListener(new AnimatorListenerAdapter() {
            @Override
            public void onAnimationEnd(Animator animation) {
                params.height = ViewGroup.LayoutParams.WRAP_CONTENT;
                view.setLayoutParams(params);
                view.setAlpha(1f);
                if (endAction != null) endAction.run();
            }
        });
        animator.start();
    }

    /** Collapse a container from its current height to zero with a fade out. */
    void animateCollapse(View view, Runnable endAction) {
        if (view == null) {
            if (endAction != null) endAction.run();
            return;
        }
        int startHeight = view.getHeight();
        if (startHeight <= 0) {
            if (endAction != null) endAction.run();
            return;
        }
        ViewGroup.LayoutParams params = view.getLayoutParams();
        ValueAnimator animator = ValueAnimator.ofInt(startHeight, 0);
        animator.setDuration(200);
        animator.setInterpolator(EMPHASIZED);
        animator.addUpdateListener(animation -> {
            params.height = (Integer) animation.getAnimatedValue();
            view.setLayoutParams(params);
            view.setAlpha(1f - animation.getAnimatedFraction());
        });
        animator.addListener(new AnimatorListenerAdapter() {
            @Override
            public void onAnimationEnd(Animator animation) {
                params.height = 0;
                view.setLayoutParams(params);
                view.setAlpha(0f);
                if (endAction != null) endAction.run();
            }
        });
        animator.start();
    }

    /** Text button: primary foreground, transparent background, M3 TextButton style. */
    TextView textButton(String label, Runnable action) {
        TextView button = text(label, 14f, PRIMARY);
        button.setTypeface(sansMedium);
        button.setGravity(Gravity.CENTER);
        button.setPadding(dp(14), dp(10), dp(14), dp(10));
        button.setClickable(true);
        button.setOnClickListener(v -> action.run());
        return (TextView) pressable(button);
    }

    /** Tonal button: secondary container background. */
    TextView tonalButton(String label, Runnable action) {
        TextView button = text(label, 14f, PRIMARY);
        button.setTypeface(sansMedium);
        button.setBackground(rounded(CARD_HIGH, 18, OUTLINE, 1f));
        button.setGravity(Gravity.CENTER);
        button.setPadding(dp(18), dp(11), dp(18), dp(11));
        button.setClickable(true);
        button.setOnClickListener(v -> action.run());
        return (TextView) pressable(button);
    }

    /** High-contrast primary action button for core actions such as boot patching. */
    TextView primaryButton(String label, Runnable action) {
        TextView button = text(label, 14.5f, ON_PRIMARY_BG);
        button.setTypeface(sansMedium);
        button.setBackground(rounded(PRIMARY_BG, 18));
        button.setGravity(Gravity.CENTER);
        button.setPadding(dp(18), dp(13), dp(18), dp(13));
        button.setClickable(true);
        button.setElevation(dp(1));
        button.setOnClickListener(v -> action.run());
        return (TextView) pressable(button);
    }

    /** M3 extended FAB: 56dp circle, primary container, hand-drawn plus icon. */
    View fab(Runnable action) {
        FrameLayout fab = new FrameLayout(context);
        fab.setBackground(shape(PRIMARY_BG, 28));
        fab.setClickable(true);
        fab.setFocusable(true);
        fab.setElevation(dp(6));
        fab.setOnClickListener(v -> action.run());

        View plus = icon(ICON_PLUS, ON_PRIMARY_BG, 24);
        fab.addView(plus, new FrameLayout.LayoutParams(dp(24), dp(24), Gravity.CENTER));
        return pressable(fab);
    }

    // ------------------------------------------------------------ Hand-drawn icons

    static final int ICON_HOME = 0;
    static final int ICON_MODULES = 1;
    static final int ICON_API = 2;
    static final int ICON_PLUS = 3;

    View icon(int type, int color, int sizeDp) {
        Glyph glyph = new Glyph(context, type, color);
        glyph.setLayoutParams(new LinearLayout.LayoutParams(dp(sizeDp), dp(sizeDp)));
        return glyph;
    }

    void tintIcon(View view, int color) {
        if (view instanceof Glyph) {
            ((Glyph) view).setColor(color);
        }
    }

    private static final class Glyph extends View {
        private final int type;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();

        Glyph(Context context, int type, int color) {
            super(context);
            this.type = type;
            paint.setColor(color);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);
            paint.setStrokeWidth(sizeDpStub());
        }

        void setColor(int color) {
            paint.setColor(color);
            invalidate();
        }

        private float sizeDpStub() {
            return 2f * getResources().getDisplayMetrics().density;
        }

        @Override
        protected void onDraw(Canvas canvas) {
            float width = getWidth();
            float height = getHeight();
            float stroke = 2f * getResources().getDisplayMetrics().density;
            paint.setStrokeWidth(stroke);
            path.reset();
            switch (type) {
                case ICON_HOME: {
                    float left = width * 0.18f;
                    float right = width * 0.82f;
                    float top = height * 0.45f;
                    float bottom = height * 0.84f;
                    path.moveTo(left, top);
                    path.lineTo(width * 0.5f, height * 0.18f);
                    path.lineTo(right, top);
                    path.moveTo(left, top);
                    path.lineTo(left, bottom);
                    path.lineTo(right, bottom);
                    path.lineTo(right, top);
                    break;
                }
                case ICON_MODULES: {
                    float gap = width * 0.10f;
                    float size = width * 0.30f;
                    for (int row = 0; row < 2; row++) {
                        for (int column = 0; column < 2; column++) {
                            float x = width * 0.17f + column * (size + gap);
                            float y = height * 0.17f + row * (size + gap);
                            path.addRoundRect(x, y, x + size, y + size,
                                    size * 0.25f, size * 0.25f, Path.Direction.CW);
                        }
                    }
                    break;
                }
                default: {
                    if (type == ICON_PLUS) {
                        float arm = width * 0.26f;
                        path.moveTo(width * 0.5f - arm, height * 0.5f);
                        path.lineTo(width * 0.5f + arm, height * 0.5f);
                        path.moveTo(width * 0.5f, height * 0.5f - arm);
                        path.lineTo(width * 0.5f, height * 0.5f + arm);
                    } else {
                        float left = width * 0.30f;
                        float right = width * 0.70f;
                        float mid = height * 0.5f;
                        path.moveTo(width * 0.45f, height * 0.25f);
                        path.lineTo(left, mid);
                        path.lineTo(width * 0.45f, height * 0.75f);
                        path.moveTo(width * 0.55f, height * 0.25f);
                        path.lineTo(right, mid);
                        path.lineTo(width * 0.55f, height * 0.75f);
                    }
                    break;
                }
            }
            canvas.drawPath(path, paint);
        }
    }

    View divider() {
        View line = new View(context);
        line.setBackgroundColor(0x3349454F);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, dp(1));
        params.topMargin = dp(10);
        line.setLayoutParams(params);
        return line;
    }
}
