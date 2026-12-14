package org.dmcrecomp.port;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.util.AttributeSet;
import android.view.View;

/**
 * Faint, diagonal, tiled creator watermark ("MADE BY SINN") drawn behind the
 * portrait launcher. Purely decorative: not clickable, not focusable.
 */
public class WatermarkView extends View {

    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final String text;

    public WatermarkView(Context context) {
        this(context, null);
    }

    public WatermarkView(Context context, AttributeSet attrs) {
        super(context, attrs);
        text = context.getString(R.string.watermark_text);
        float density = getResources().getDisplayMetrics().density;
        paint.setColor(0x0FFFFFFF);            /* ~6% white */
        paint.setTextSize(15f * density);
        paint.setTypeface(Typeface.create("sans-serif-condensed", Typeface.BOLD));
        paint.setLetterSpacing(0.35f);
        setClickable(false);
        setFocusable(false);
        setWillNotDraw(false);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        int w = getWidth();
        int h = getHeight();
        if (w <= 0 || h <= 0) return;

        float density = getResources().getDisplayMetrics().density;
        float stepX = paint.measureText(text) + 56f * density;
        float stepY = 92f * density;
        float diag = (float) Math.hypot(w, h);

        canvas.save();
        canvas.rotate(-28f, w / 2f, h / 2f);
        int row = 0;
        for (float y = (h - diag) / 2f; y < (h + diag) / 2f; y += stepY, ++row) {
            float offset = (row % 2 == 0) ? 0f : stepX / 2f;
            for (float x = (w - diag) / 2f - offset; x < (w + diag) / 2f; x += stepX) {
                canvas.drawText(text, x, y, paint);
            }
        }
        canvas.restore();
    }
}
