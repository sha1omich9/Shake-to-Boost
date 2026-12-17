package com.shakeboost.overlay;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapShader;
import android.graphics.Canvas;
import android.graphics.Matrix;
import android.graphics.Paint;
import android.graphics.Shader;
import android.view.View;

/**
 * One narrow edge strip that paints a static, tiling halftone PNG.
 *
 * The bitmap shader is built once in the constructor; {@link #onDraw(Canvas)}
 * only issues a single {@code drawRect}. All motion is applied by the parent
 * through RenderNode-backed {@code alpha} and {@code translationY} properties,
 * so no display list is re-recorded during the animation.
 */
public final class StripView extends View {

    public static final int HORIZONTAL = 0;
    public static final int VERTICAL = 1;

    private final boolean vertical;
    private final boolean reversed;
    private final Paint paint;
    private Bitmap tile;
    private BitmapShader shader;
    private Matrix shaderMatrix;

    public StripView(Context context, Bitmap tile, int orientation, boolean reversed) {
        super(context);
        this.tile = tile;
        this.vertical = orientation == VERTICAL;
        this.reversed = reversed;
        this.paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.FILTER_BITMAP_FLAG);
        this.paint.setStyle(Paint.Style.FILL);
        setWillNotDraw(false);
        if (tile != null) {
            // Horizontal strips (80x20 tile) repeat along X (period 80 px) and
            // clamp along Y (gradient large-at-outer-edge -> small-at-inner).
            // Vertical strips (24x80 tile) repeat along Y (period 80 px) and
            // clamp along X.
            Shader.TileMode tileX = vertical ? Shader.TileMode.CLAMP : Shader.TileMode.REPEAT;
            Shader.TileMode tileY = vertical ? Shader.TileMode.REPEAT : Shader.TileMode.CLAMP;
            shader = new BitmapShader(tile, tileX, tileY);
            if (reversed) {
                // Rotate the tile 180 degrees so the large dots sit on the
                // outer screen edge for bottom and right strips.
                shaderMatrix = new Matrix();
                shaderMatrix.setRotate(180f, tile.getWidth() / 2f, tile.getHeight() / 2f);
                shader.setLocalMatrix(shaderMatrix);
            }
            paint.setShader(shader);
        }
    }

    @Override
    protected void onDraw(Canvas canvas) {
        Bitmap bitmap = tile;
        if (bitmap == null || bitmap.isRecycled()) {
            return;
        }
        int width = getWidth();
        int height = getHeight();
        if (width <= 0 || height <= 0) {
            return;
        }
        canvas.drawRect(0f, 0f, width, height, paint);
    }

    /**
     * Drops shader/bitmap references when the overlay session ends.
     */
    public void release() {
        paint.setShader(null);
        shader = null;
        shaderMatrix = null;
        tile = null;
    }
}
