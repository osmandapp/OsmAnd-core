package net.osmand.core.android;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Matrix;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.system.ErrnoException;
import android.system.Os;
import android.util.AttributeSet;
import android.util.Log;
import android.widget.FrameLayout;
import android.os.SystemClock;
import android.opengl.GLSurfaceView;

import net.osmand.core.jni.AreaI;
import net.osmand.core.jni.ElevationConfiguration;
import net.osmand.core.jni.GridConfiguration;
import net.osmand.core.jni.FColorRGB;
import net.osmand.core.jni.FColorARGB;
import net.osmand.core.jni.IMapElevationDataProvider;
import net.osmand.core.jni.IMapKeyedSymbolsProvider;
import net.osmand.core.jni.IMapLayerProvider;
import net.osmand.core.jni.IMapRenderer;
import net.osmand.core.jni.IMapTiledDataProvider;
import net.osmand.core.jni.IMapTiledSymbolsProvider;
import net.osmand.core.jni.MapLayerConfiguration;
import net.osmand.core.jni.SymbolSubsectionConfiguration;
import net.osmand.core.jni.MapRendererConfiguration;
import net.osmand.core.jni.MapRendererDebugSettings;
import net.osmand.core.jni.MapRendererSetupOptions;
import net.osmand.core.jni.MapState;
import net.osmand.core.jni.MapStubStyle;
import net.osmand.core.jni.PointI;
import net.osmand.core.jni.PointD;
import net.osmand.core.jni.QVectorPointI;
import net.osmand.core.jni.ZoomLevel;
import net.osmand.core.jni.MapSymbolInformationList;
import net.osmand.core.jni.MapAnimator;
import net.osmand.core.jni.MapMarkersAnimator;
import net.osmand.core.jni.MapRendererFramePreparedObservable;
import net.osmand.core.jni.MapRendererTargetChangedObservable;

import javax.microedition.khronos.egl.EGL10;
import javax.microedition.khronos.egl.EGL11;
import javax.microedition.khronos.egl.EGLConfig;
import javax.microedition.khronos.egl.EGLContext;
import javax.microedition.khronos.egl.EGLDisplay;
import javax.microedition.khronos.egl.EGLSurface;
import javax.microedition.khronos.opengles.GL10;

import java.nio.ByteBuffer;
import java.util.ArrayList;
import java.util.List;

/**
 * Base abstract class for all map renderers, based on native OsmAndCore::IMapRenderer.
 * <p/>
 * Created by Alexey Pelykh on 25.11.2014.
 */
public abstract class MapRendererView extends FrameLayout {
    private static final String TAG = "OsmAndCore:Android/MapRendererView";

    static {
        // Run before any EGL use in this class, including the static MSAA probe.
        applyXclipse540PipelineCacheWorkaround();
    }

    private static void applyXclipse540PipelineCacheWorkaround() {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.S
                || !"samsung".equalsIgnoreCase(Build.MANUFACTURER)) {
            return;
        }

        // Exynos 1580 contains Xclipse 540. GL_RENDERER would require EGL initialization,
        // which is too late to configure ANGLE's pipeline-cache loading.
        String socModel = Build.SOC_MODEL.replace(" ", "");
        if (!"exynos1580".equalsIgnoreCase(socModel)
                && !"s5e8855".equalsIgnoreCase(socModel)
                && !"s5e8855".equalsIgnoreCase(Build.HARDWARE)) {
            return;
        }

        String variable = "ANGLE_FEATURE_OVERRIDES_ENABLED";
        String feature = "disablePipelineCacheLoadForTesting";
        String overrides = Os.getenv(variable);
        if (overrides != null) {
            for (String override : overrides.split(":")) {
                if (feature.equalsIgnoreCase(override.trim())) {
                    return;
                }
            }
        }

        // Preserve other feature overrides already present in the process environment.
        String value = overrides == null || overrides.isEmpty() ? feature : overrides + ":" + feature;
        try {
            Os.setenv(variable, value, true);
            Log.i(TAG, "Enabled ANGLE pipeline-cache loading workaround for Xclipse 540");
        } catch (ErrnoException e) {
            Log.w(TAG, "Failed to enable ANGLE pipeline-cache loading workaround", e);
        }
    }

    /**
     * Maximum time the calling thread is allowed to be blocked while waiting for the EGL
     * thread to release rendering or to stop. The EGL thread is abandoned when it doesn't
     * manage to do that in time, so that the main thread never hangs on a stalled GPU driver
     */
    private final static long RELEASE_STOP_TIMEOUT = 1500;

    /**
     * Reference to OsmAndCore::IMapRenderer instance
     */
    protected IMapRenderer _mapRenderer;

    /**
     * Map renderer that is ready to export
     */
    protected volatile IMapRenderer _exportableMapRenderer;

    /**
     * Main rendering view
     */
    private RenderingView _renderingView;

    /**
     * Optional byte buffer for offscreen rendering
     */
    private ByteBuffer _byteBuffer;

    /**
     * Optional bitmap for offscreen rendering
     */
    private Bitmap _resultBitmap;
    private Bitmap _flippedBitmap = null;
    private Canvas _flipCanvas = null;
    private Matrix _flipMatrix = null;
    /**
     * Offscreen rendering result is ready
     */
    private volatile boolean _renderingResultIsReady;

    /**
     * Rendering global parameters
     */
    private volatile boolean _frameReadingMode;
    private volatile int _maxFrameRate;
    private volatile long _maxFrameTime;
    private volatile boolean _isRenderingActive;

    /**
     * Rendering time metrics
     */
    private long _frameStartTime;
    private long _frameTotalTime;
    private long _frameRenderTime;
    private long _frameGPUFinishTime;
    private volatile float _frameRate;
    private volatile float _frameIdleTime;
    private volatile float _frameGPUWaitTime;
    private volatile float _frameRateLast1K;
    private volatile float _frameIdleTimeLast1K;
    private volatile float _frameGPUWaitTimeLast1K;

    /**
     * Reference to OsmAndCore::MapAnimator instance
     */
    protected MapAnimator _mapAnimator;
    private long _mapAnimationStartTime;
    private boolean _mapAnimationFinished;

    /**
     * Reference to OsmAndCore::MapMarkersAnimator instance
     */
    protected MapMarkersAnimator _mapMarkersAnimator;
    private long _mapMarkersAnimationStartTime;
    private boolean _mapMarkersAnimationFinished;

    /**
     * Only instance of GPU-worker thread epilogue. Since reference to it is maintained,
     * transferring ownership to native code via SWIG is not needed.
     */
    private final GpuWorkerThreadEpilogue _gpuWorkerThreadEpilogue = new GpuWorkerThreadEpilogue();

    /**
     * Only instance of GPU-worker thread prologue. Since reference to it is maintained,
     * transferring ownership to native code via SWIG is not needed.
     */
    private final GpuWorkerThreadPrologue _gpuWorkerThreadPrologue = new GpuWorkerThreadPrologue();

    /**
     * Only instance of render request callback. The renderer calls it from every state setter,
     * so it is pinned with a strong JNI reference while a renderer is set up, see
     * {@link #pinRenderRequestCallback()}.
     */
    private final RenderRequestCallback _renderRequestCallback = new RenderRequestCallback();

    /**
     * Idle-transition listener, called from the render thread at frame end
     * whenever the idle state flips (false->true = the current batch of work
     * finished). At most one listener: the print pipeline is the consumer.
     */
    public interface OnIdleStateChangedListener {
        void onIdleStateChanged(boolean isIdle);
    }

    private volatile OnIdleStateChangedListener _idleStateChangedListener;
    private final IMapRenderer.IIdleStateChangedCallback _idleStateChangedCallback =
            new IMapRenderer.IIdleStateChangedCallback() {
        @Override
        public void method(boolean isIdle) {
            // Render thread. Must not re-enter the renderer; the listener is
            // expected to be cheap (set a flag / count down a latch).
            OnIdleStateChangedListener listener = _idleStateChangedListener;
            if (listener != null) {
                try {
                    listener.onIdleStateChanged(isIdle);
                } catch (Throwable e) {
                    // An exception thrown out of a director method terminates
                    // the process — same guard as RenderRequestCallback.
                    Log.e(TAG, "Idle-state listener threw", e);
                }
            }
        }
    };

    public MapRendererSetupOptions setupOptions = new MapRendererSetupOptions();

    enum EGLThreadOperation {
        NO_OPERATION,
        CHOOSE_CONFIG,
        CREATE_CONTEXTS,
        CREATE_WINDOW_SURFACE,
        CREATE_PIXELBUFFER_SURFACE,
        INITIALIZE_RENDERING,
        RENDER_FRAME,
        RELEASE_RENDERING,
        DESTROY_SURFACE,
        DESTROY_CONTEXTS
    }

    /**
     * EGL Thread
     */
    public volatile EGLThread eglThread;

    /**
     * Width and height of current window
     */
    private int _windowWidth;
    private int _windowHeight;
    private boolean _inWindow;

    private int frameId;

    /**
     * Rendering is meant to be initialized for the first time
     */
    private volatile boolean isInitializing;

    /**
     * Rendering is meant to be reinitialized
     */
    private volatile boolean isReinitializing;

    /**
     * Rendering is suspended, but renderer needs to be kept initialized
     */
    private volatile boolean isSuspended;

    /**
     * Renderer was handed over to another view, which owns it from now on
     */
    private volatile boolean isHandedOver;

    /**
     * Target surface is present and ready for drawing
     */
    private volatile boolean isSurfaceReady;

    /**
     * OpenGL view is started and ready for rendering
     */
    private volatile boolean isViewStarted;

    /**
     * View is on pause
     */
    private volatile boolean isPaused;

    /**
     * Rendering should be initialized after view is resumed
     */
    private volatile boolean initOnResume;

    private List<MapRendererViewListener> listeners = new ArrayList<>();

    public interface MapRendererViewListener {
        void onUpdateFrame(MapRendererView mapRenderer);
        void onFrameReady(MapRendererView mapRenderer);
    }

    public MapRendererView(Context context) {
        this(context, null);
    }

    public MapRendererView(Context context, AttributeSet attrs) {
        this(context, attrs, 0);
    }

    public MapRendererView(Context context, AttributeSet attrs, int defaultStyle) {
        super(context, attrs, defaultStyle);
    }

    public synchronized void setupRenderer(Context context, int bitmapWidth, int bitmapHeight, MapRendererView oldView) {
        Log.v(TAG, "setupRenderer()");
        NativeCore.checkIfLoaded();

        if (_mapRenderer != null) {
            synchronized (_mapRenderer) {
                _exportableMapRenderer = null;
                stopRenderingView();
                if (!isSuspended && _mapRenderer.isRenderingInitialized()) {
                    Log.v(TAG, "Rendering release due to setupRenderer()");
                    releaseRendering(RELEASE_STOP_TIMEOUT);
                }
                removeRenderingView();
            }
        }

        if (isHandedOver) {
            // The renderer and the EGL thread belong to the view that took them over, so they
            // must be neither reused nor stopped here. The view owns a renderer again from now
            // on: a new one, or one taken over in its turn, as it happens when rendering comes
            // back from Android Auto to the phone
            _mapRenderer = null;
            eglThread = null;
            isSuspended = false;
            isHandedOver = false;
        }

        _inWindow = (bitmapWidth == 0 || bitmapHeight == 0);

        _windowWidth = bitmapWidth;
        _windowHeight = bitmapHeight;

        _byteBuffer = _inWindow ? null : ByteBuffer.allocateDirect(bitmapWidth * bitmapHeight * 4);

        // Set display density factor
        setupOptions.setDisplayDensityFactor(_inWindow ? getResources().getDisplayMetrics().density : 1.0f);

        // Disable battery saving mode
        setMaximumFrameRate(0);

        // Get already present renderer if available
        IMapRenderer oldRenderer = oldView != null ? oldView.suspendRenderer() : null;
        if (oldRenderer != null) {
            oldView.rendererWasHandedOver();
        }

        if (oldRenderer == null) {

            isReinitializing = (isSuspended && _mapRenderer != null && _mapRenderer.isRenderingInitialized());
            if (!isReinitializing) {
                Log.v(TAG, "Setting up new renderer to initialize...");
                // Nothing of the present renderer is reused: its rendering is released by now,
                // and its thread would otherwise be left waiting forever
                stopEglThread();
                eglThread = new EGLThread("OpenGLThread");
                eglThread.start();
                _mapRenderer = createMapRendererInstance();
                isInitializing = true;
                isSuspended = false;
            } else {
                Log.v(TAG, "Setting up present renderer to reinitialize...");
                isInitializing = false;
            }
        } else {
            Log.v(TAG, "Setting up provided renderer to reinitialize...");

            if (_mapRenderer != oldRenderer && isSuspended && _mapRenderer.isRenderingInitialized()) {
                Log.v(TAG, "Releasing suspended renderer...");
                releaseSuspendedRenderer();
            }
            if (eglThread != oldView.eglThread) {
                // The present thread is replaced by the one of the old view, so it has to be
                // stopped, or it would be left waiting forever with its EGL contexts alive
                stopEglThread();
            }

            // Use previous frame rate limit for battery saving mode
            setMaximumFrameRate(oldView.getMaximumFrameRate());

            // Use present renderer
            _mapRenderer = oldRenderer;
            // This view now owns a renderer that may carry a stale
            // idle-transition registration from a previous owner (e.g. an
            // offscreen print view that skipped its cleanup) — drop it: the
            // bound director belongs to that view, and this view's listener
            // state is independent.
            try {
                _mapRenderer.clearIdleStateChangedCallback();
            } catch (Throwable e) {
                Log.w(TAG, "Failed to clear a stale idle-state callback", e);
            }

            // Reinitialize renderer
            isInitializing = false;
            isReinitializing = true;

            // Take all EGL references from old map renderer view
            eglThread = oldView.eglThread;

            // Reset rendering options for current view
            if (eglThread.gpuWorkerContext != null && eglThread.gpuWorkerFakeSurface != null) {
                setupOptions.setGpuWorkerThreadEnabled(true);
                setupOptions.setGpuWorkerThreadPrologue(_gpuWorkerThreadPrologue.getBinding());
                setupOptions.setGpuWorkerThreadEpilogue(_gpuWorkerThreadEpilogue.getBinding());
            } else {
                setupOptions.setGpuWorkerThreadEnabled(false);
                setupOptions.setGpuWorkerThreadPrologue(null);
                setupOptions.setGpuWorkerThreadEpilogue(null);
            }
            pinRenderRequestCallback();
            pinGpuWorkerCallbacks();
            setupOptions.setFrameUpdateRequestCallback(_renderRequestCallback.getBinding());
            _mapRenderer.setup(setupOptions);
        }

        // Create map animator for that map
        if (_mapAnimator == null) {
            _mapAnimator = new MapAnimator(false);
        }
        _mapAnimator.setMapRenderer(_mapRenderer);

        // Create map markers animator
        if (_mapMarkersAnimator == null) {
            _mapMarkersAnimator = new MapMarkersAnimator();
        }
        _mapMarkersAnimator.setMapRenderer(_mapRenderer);

        synchronized (_mapRenderer) {
            initOnResume = isPaused;
            startRenderingView(context);
        }
    }

    public boolean setViewport(AreaI viewport, boolean forceUpdate) {
        return this._mapRenderer.setViewport(viewport, forceUpdate);
    }

    public boolean setViewportScale(double scale, boolean forceUpdate) {
        return this._mapRenderer.setViewportScale(scale, forceUpdate);
    }

    public boolean setViewportShift(int x, int y, boolean forceUpdate) {
        return this._mapRenderer.setViewportShift(x, y, forceUpdate);
    }

    public double getMaxViewportScale() {
        return this._mapRenderer.getMaxViewportScale();
    }

    @Override
    public void setVisibility(int visibility) {
        if (_renderingView != null) {
            _renderingView.setVisibility(visibility);
        }
        super.setVisibility(visibility);
    }

    public void addListener(MapRendererViewListener listener) {
        synchronized (_mapRenderer) {
            if (!isSuspended && !this.listeners.contains(listener)) {
                List<MapRendererViewListener> listeners = new ArrayList<>();
                listeners.addAll(this.listeners);
                listeners.add(listener);
                this.listeners = listeners;
            }
        }
    }

    public void removeListener(MapRendererViewListener listener) {
        synchronized (_mapRenderer) {
            if (!isSuspended && this.listeners.contains(listener)) {
                List<MapRendererViewListener> listeners = new ArrayList<>();
                listeners.addAll(this.listeners);
                listeners.remove(listener);
                this.listeners = listeners;
            }
        }
    }

    /**
     * Method to create instance of OsmAndCore::IMapRenderer
     *
     * @return Reference to OsmAndCore::IMapRenderer instance
     */
    protected abstract IMapRenderer createMapRendererInstance();

	public Bitmap getBitmap() {
		// Fast return to avoid deep nesting
		if (isSuspended || _byteBuffer == null) {
			return null;
		}

		// Lazy initialization of the source bitmap, or recreate if dimensions changed
		if (_resultBitmap == null || _resultBitmap.getWidth() != _windowWidth || _resultBitmap.getHeight() != _windowHeight) {
			_resultBitmap = Bitmap.createBitmap(_windowWidth, _windowHeight, Bitmap.Config.ARGB_8888);
		}

		boolean newlyRendered = false;

		if (_renderingResultIsReady) {
			synchronized (_byteBuffer) {
				// Double check inside the monitor lock
				if (_renderingResultIsReady) {
					_byteBuffer.rewind();
					_resultBitmap.copyPixelsFromBuffer(_byteBuffer);
					_renderingResultIsReady = false;
					newlyRendered = true;
				}
			}
		}

		// Only process the flip if a new frame was just copied
		if (newlyRendered && _frameReadingMode) {
			// Initialize flip resources once to prevent memory churn, or recreate if dimensions changed
			if (_flippedBitmap == null || _flippedBitmap.getWidth() != _windowWidth || _flippedBitmap.getHeight() != _windowHeight) {
				_flippedBitmap = Bitmap.createBitmap(_windowWidth, _windowHeight, Bitmap.Config.ARGB_8888);
				_flipCanvas = new Canvas(_flippedBitmap);

				_flipMatrix = new Matrix();
				_flipMatrix.setScale(1.0f, -1.0f);
				// Translate the image back into the positive view space after flipping
				_flipMatrix.postTranslate(0, _windowHeight);
			}

			// Draw the raw bitmap onto the flipped bitmap using the matrix
			_flipCanvas.drawBitmap(_resultBitmap, _flipMatrix, null);
		}

		// Return the appropriate bitmap based on the mode
		return _frameReadingMode ? _flippedBitmap : _resultBitmap;
	}

    public synchronized IMapRenderer suspendRenderer() {
        Log.v(TAG, "suspendRenderer()");

        if (_mapRenderer == null || !_mapRenderer.isRenderingInitialized() || _exportableMapRenderer == null) {
            return null;
        }

        synchronized (_mapRenderer) {
            stopRenderingView();
            if (isSuspended) {
                Log.v(TAG, "Renderer was already suspended");
                return null;
            } else {
                Log.v(TAG, "Suspending renderer to reuse it in other view");
                isSuspended = true;
                isInitializing = false;
                isReinitializing = false;
            }
            removeRenderingView();

            // Clean up data
            listeners = new ArrayList<>();
            _mapAnimator = null;
            _mapMarkersAnimator = null;
        }
        return _exportableMapRenderer.isRenderingInitialized() ? _exportableMapRenderer : null;
    }

    /**
     * Marks a view whose renderer has just been taken over by another one. Its renderer and its
     * EGL thread belong to that view from now on, so {@link #stopRenderer()} must not release
     * them, and the same renderer can't be handed over a second time
     */
    private synchronized void rendererWasHandedOver() {
        _exportableMapRenderer = null;
        isHandedOver = true;
    }

    public synchronized void stopRenderer() {
        Log.v(TAG, "stopRenderer()");

        if (_mapRenderer == null) {
            Log.w(TAG, "Can't stop absent renderer");
            unpinRenderRequestCallback();
            unpinGpuWorkerCallbacks();
            return;
        }

        if (isHandedOver) {
            // Renderer and EGL thread are owned by the view that took them over
            Log.w(TAG, "Can't stop the renderer that was handed over");
            _mapRenderer = null;
            eglThread = null;
            unpinRenderRequestCallback();
            unpinGpuWorkerCallbacks();
            return;
        }

        synchronized (_mapRenderer) {
            if (isSuspended) {
                if (_mapRenderer.isRenderingInitialized()) {
                    Log.v(TAG, "Stopping suspended renderer...");
                    releaseSuspendedRenderer();
                }
            } else {
                Log.v(TAG, "Stopping active renderer...");
                stopRenderingView();
                releaseRendering(RELEASE_STOP_TIMEOUT);
                removeRenderingView();
            }
            // Clean up data
            listeners = new ArrayList<>();
            _mapAnimator = null;
            _mapMarkersAnimator = null;
        }

        stopEglThread();
        unpinRenderRequestCallback();
        unpinGpuWorkerCallbacks();
    }

    /**
     * Pins the Java object of the frame request callback with a strong JNI global reference.
     *
     * A SWIG director created from Java is held by native code through a weak global reference,
     * and every call into it starts with NewLocalRef on that weak reference. ART blocks such a
     * call while the GC is processing references, which takes seconds on a loaded heap. The
     * renderer calls this callback from every state setter, so a setter called on the main
     * thread (my location, heading, target...) waited out the reference processing of every
     * GC, either directly or through the requested state mutex held by another thread stuck in
     * the same call. Releasing the ownership turns the weak reference into a strong one, which
     * is decoded without waiting.
     *
     * The strong reference keeps this view reachable, so it is dropped again in
     * {@link #unpinRenderRequestCallback()} once the view has no renderer to be called from.
     */
    private void pinRenderRequestCallback() {
        _renderRequestCallback.swigReleaseOwnership();
    }

    private void unpinRenderRequestCallback() {
        _renderRequestCallback.swigTakeOwnership();
    }

    /**
     * Same as {@link #pinRenderRequestCallback()} for the GPU worker thread prologue and
     * epilogue, which the GPU worker thread calls around every batch of uploads. A wait there
     * stalls the uploads, and the render thread that waits for them, for the whole reference
     * processing of a GC.
     */
    private void pinGpuWorkerCallbacks() {
        _gpuWorkerThreadPrologue.swigReleaseOwnership();
        _gpuWorkerThreadEpilogue.swigReleaseOwnership();
    }

    private void unpinGpuWorkerCallbacks() {
        _gpuWorkerThreadPrologue.swigTakeOwnership();
        _gpuWorkerThreadEpilogue.swigTakeOwnership();
    }

    // NOTE: Zero timeout means waiting for the rendering to be released indefinitely. That's
    // only safe for the calls made from the rendering view thread, which has no frame in flight
    // while it creates or destroys an EGL context
    private void releaseRendering() {
        releaseRendering(0);
    }

    private void releaseRendering(long timeout) {
        Log.v(TAG, "releaseRendering()");
        EGLThread thread = eglThread;
        if (thread != null && !isSuspended && _mapRenderer != null
                && _mapRenderer.isRenderingInitialized()) {
            Log.v(TAG, "Release rendering...");
            boolean released;
            synchronized (thread) {
                thread.mapRenderer = _mapRenderer;
                released = thread.startAndCompleteOperation(
                    EGLThreadOperation.RELEASE_RENDERING, timeout);
            }
            if (!released && timeout > 0) {
                abandonEglThread(thread);
            }
        }
    }

    // NOTE: Rendering of a suspended renderer is released by the EGL thread that keeps it,
    // since the rendering view of this view is already gone
    private void releaseSuspendedRenderer() {
        EGLThread thread = eglThread;
        if (thread == null) {
            return;
        }
        boolean released;
        synchronized (thread) {
            thread.mapRenderer = _mapRenderer;
            released = thread.startAndCompleteOperation(
                EGLThreadOperation.RELEASE_RENDERING, RELEASE_STOP_TIMEOUT);
        }
        if (!released) {
            abandonEglThread(thread);
        }
    }

    private void stopEglThread() {
        EGLThread thread = eglThread;
        if (thread == null) {
            return;
        }
        if (!thread.abandoned) {
            synchronized (thread) {
                thread.stopThread = true;
                thread.notifyAll();
                long deadline = SystemClock.uptimeMillis() + RELEASE_STOP_TIMEOUT;
                while (!thread.isStopped) {
                    long timeToWait = deadline - SystemClock.uptimeMillis();
                    if (timeToWait <= 0) {
                        Log.e(TAG, "EGL thread didn't stop in time, abandoning it");
                        thread.abandoned = true;
                        break;
                    }
                    try {
                        thread.wait(timeToWait);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                        break;
                    }
                }
            }
        }
        eglThread = null;
    }

    /**
     * Gives up on an EGL thread that is stuck inside a GPU driver call. It stops and destroys
     * its EGL resources by itself once that call returns, and every operation requested from
     * it in the meantime returns at once. The renderer is left to it, because the operation
     * that didn't complete may still be using it.
     *
     * The thread stays referenced on purpose: the rendering view thread still locks it while
     * it tears its own EGL context down, which happens right after this on the destroy path
     */
    private void abandonEglThread(EGLThread thread) {
        Log.e(TAG, "EGL thread didn't complete the operation in time, abandoning it");
        synchronized (thread) {
            thread.abandoned = true;
            thread.stopThread = true;
            thread.notifyAll();
        }
        _exportableMapRenderer = null;
        _mapRenderer = null;
    }

    public void startRenderingView(Context context) {
        Log.v(TAG, "startRenderingView()");
        if (context != null) {
            _renderingView = new RenderingView(context);
            _renderingView.isOffscreen = !_inWindow;
        }
        if (_renderingView != null && (context == null || !initOnResume)) {
            _renderingView.setPreserveEGLContextOnPause(true);
            _renderingView.setEGLContextClientVersion(3);
            eglThread.configChooser =
                new ComponentSizeChooser(RED_SIZE, GREEN_SIZE, BLUE_SIZE,
                                       ALPHA_SIZE, DEPTH_SIZE, STENCIL_SIZE);
            _renderingView.setEGLConfigChooser(eglThread.configChooser);
            _renderingView.setEGLContextFactory(new EGLContextFactory());
            _renderingView.setEGLWindowSurfaceFactory(
                _inWindow ? new WindowSurfaceFactory() : new PixelbufferSurfaceFactory(_windowWidth, _windowHeight));
            _renderingView.setRenderer(new RendererProxy());
            _renderingView.setRenderMode(GLSurfaceView.RENDERMODE_WHEN_DIRTY);
            isViewStarted = true;
            _renderingView.setRenderRequestsEnabled(true);
            if (_inWindow) {
                addView(_renderingView, new LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT));
            } else {
                _renderingView.initializeView(_windowWidth, _windowHeight);
                isSurfaceReady = true;
            }
        }
    }

    public void stopRenderingView() {
        Log.v(TAG, "stopRenderingView()");
        if (_renderingView != null) {
            _renderingView.setRenderRequestsEnabled(false);
        }
        if (isViewStarted) {
            isViewStarted = false;
            if (_renderingView != null) {
                _renderingView.onPause();
            }
        } else if (initOnResume) {
            initOnResume = false;
        }
    }

    public void removeRenderingView() {
        Log.v(TAG, "removeRenderingView()");
        isSurfaceReady = false;
        if (_renderingView != null) {
            _renderingView.setRenderRequestsEnabled(false);
            if (_renderingView.isOffscreen) {
                _renderingView.removeView();
            } else {
                removeAllViews();
            }
            _renderingView = null;
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        Log.v(TAG, "onAttachedToWindow()");
        isSurfaceReady = true;
    }

    @Override
    protected void onDetachedFromWindow() {
        Log.v(TAG, "onDetachedFromWindow()");
        NativeCore.checkIfLoaded();
        if (isSurfaceReady) {
            isSurfaceReady = false;
            // Surface and context are going to be destroyed, thus try to release rendering
            // before that will happen
            Log.v(TAG, "Rendering release due to onDetachedFromWindow()");
            releaseRendering(RELEASE_STOP_TIMEOUT);
        }

        super.onDetachedFromWindow();
    }

    public final void handleOnCreate(Bundle savedInstanceState) {
        Log.v(TAG, "handleOnCreate()");
        NativeCore.checkIfLoaded();
        isSurfaceReady = true;
    }

    public final void handleOnSaveInstanceState(Bundle outState) {
        Log.v(TAG, "handleOnSaveInstanceState()");
        NativeCore.checkIfLoaded();
    }

    public final void handleOnDestroy() {
        Log.v(TAG, "handleOnDestroy()");
        NativeCore.checkIfLoaded();
        if (isSurfaceReady) {
            isSurfaceReady = false;
            // Don't delete map renderer here, since context destruction will happen later.
            // Map renderer will be automatically deleted by GC anyways. But queue
            // action to release rendering
            Log.v(TAG, "Rendering release due to handleOnDestroy()");
            releaseRendering(RELEASE_STOP_TIMEOUT);
        }
    }

    public final void handleOnLowMemory() {
        Log.v(TAG, "handleOnLowMemory()");
        NativeCore.checkIfLoaded();

        //TODO: notify IMapRenderer to unload as much resources as possible
    }

    public final void handleOnPause() {
        Log.v(TAG, "handleOnPause()");
        NativeCore.checkIfLoaded();
        isPaused = true;

        // Inform rendering view that activity was paused
        if (isViewStarted && !isSuspended && _renderingView != null) {
            _renderingView.onPause();
        }
    }

    public final void handleOnResume() {
        Log.v(TAG, "handleOnResume()");
        NativeCore.checkIfLoaded();
        isPaused = false;

        if (_renderingView != null) {
            if (initOnResume && (isInitializing || isReinitializing)) {
                initOnResume = false;
                startRenderingView(null);
            } else if (isViewStarted && !isSuspended) {
                // Inform rendering view that activity was resumed
                _renderingView.onResume();
            }
        }
    }

    public final void requestRender() {
        //Log.v(TAG, "requestRender()");
        NativeCore.checkIfLoaded();

        // Request GLSurfaceView render a frame
        if (isViewStarted && !isSuspended && _renderingView != null) {
            _renderingView.requestRender();
        }
    }

    public final MapAnimator getMapAnimator() {
        NativeCore.checkIfLoaded();

        return _mapAnimator;
    }

    public final MapMarkersAnimator getMapMarkersAnimator() {
        NativeCore.checkIfLoaded();

        return _mapMarkersAnimator;
    }

    public final MapRendererFramePreparedObservable getFramePreparedObservable() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFramePreparedObservable();
    }

    public final MapRendererTargetChangedObservable getTargetChangedObservable() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getTargetChangedObservable();
    }

    public final MapRendererConfiguration getConfiguration() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getConfiguration();
    }

    public final void setConfiguration(
            MapRendererConfiguration configuration,
            boolean forcedUpdate) {
        NativeCore.checkIfLoaded();

        _mapRenderer.setConfiguration(configuration, forcedUpdate);
    }

    public final void setConfiguration(MapRendererConfiguration configuration) {
        NativeCore.checkIfLoaded();

        _mapRenderer.setConfiguration(configuration);
    }

    public final int getDefaultWorkerThreadsLimit() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getDefaultThreadsLimit();
    }

    public final int getResourceWorkerThreadsLimit() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getResourceWorkerThreadsLimit();
    }

    public final void setResourceWorkerThreadsLimit(int limit) {
        NativeCore.checkIfLoaded();

        _mapRenderer.setResourceWorkerThreadsLimit(limit);
    }

    public final void resetResourceWorkerThreadsLimit() {
        NativeCore.checkIfLoaded();

        _mapRenderer.resetResourceWorkerThreadsLimit();
    }

    // NOTE: Both are polled from other threads (a flyover recording waits for an idle frame). Once the
    // renderer is handed over, the view that took it may release its rendering at any moment, and the
    // renderer has no resources to ask any more; the handover holds the lock of this view
    public final boolean isIdle() {
        NativeCore.checkIfLoaded();

        IMapRenderer renderer;
        synchronized (this) {
            if (isHandedOver || _mapRenderer == null) {
                return false;
            }
            renderer = _mapRenderer;
        }
        return renderer.isIdle();
    }

    public final String getNotIdleReason() {
        NativeCore.checkIfLoaded();

        IMapRenderer renderer;
        synchronized (this) {
            if (isHandedOver || _mapRenderer == null) {
                return "the renderer was handed over to another view";
            }
            renderer = _mapRenderer;
        }
        return renderer.getNotIdleReason();
    }

    public final String getGpuMemoryStats() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getGpuMemoryStats();
    }

    public final void reloadEverything() {
        NativeCore.checkIfLoaded();

        _mapRenderer.reloadEverything();
    }

    public final MapState getState() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFutureState();
    }

    public final int getWindowWidth() {
        NativeCore.checkIfLoaded();

        return _windowWidth;
    }

    public final int getWindowHeight() {
        NativeCore.checkIfLoaded();

        return _windowHeight;
    }

    public final int getFrameId() {
        return frameId;
    }

    /**
     * Quantified render progress: counts of managed resources by lifecycle
     * state plus the renderer work queues. Lets a caller show real progress
     * ("37 tiles left") and verify a completed render instead of guessing
     * from frame-id quietness.
     */
    /**
     * @return the current progress snapshot, or {@code null} when this view
     *         has no renderer of its own (handed over / released) — callers
     *         must treat null as "no render in progress here".
     */
    public final IMapRenderer.ProgressSnapshot getProgressSnapshot() {
        NativeCore.checkIfLoaded();

        IMapRenderer renderer;
        synchronized (this) {
            if (isHandedOver || _mapRenderer == null) {
                return null;
            }
            renderer = _mapRenderer;
        }
        return renderer.getProgressSnapshot();
    }

    /**
     * Registers the single idle-transition listener. Called from the render
     * thread at frame end whenever the idle state flips; registering
     * re-baselines, so the listener only hears transitions that happen after
     * registration. Pass {@code null} to unregister. Must be called before
     * the render that should be observed (the callback fires at frame end).
     */
    public final void setOnIdleStateChangedListener(OnIdleStateChangedListener listener) {
        NativeCore.checkIfLoaded();

        _idleStateChangedListener = listener;
        IMapRenderer renderer;
        synchronized (this) {
            if (isHandedOver || _mapRenderer == null) {
                return;
            }
            renderer = _mapRenderer;
        }
        if (listener != null) {
            renderer.setIdleStateChangedCallback(_idleStateChangedCallback.getBinding());
            // Same pinning contract as the render request callback: an
            // unpinned director is held natively through a weak global
            // reference, and every callback would wait out the GC's
            // reference processing; a dropped view would even dangle it.
            _idleStateChangedCallback.swigReleaseOwnership();
        } else {
            renderer.clearIdleStateChangedCallback();
            _idleStateChangedCallback.swigTakeOwnership();
        }
    }

    public MapSymbolInformationList getSymbolsAt(PointI screenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSymbolsAt(screenPoint);
    }

    public MapSymbolInformationList getSymbolsIn(AreaI screenPoint, boolean strict) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSymbolsIn(screenPoint, strict);
    }

    public MapSymbolInformationList getSymbolsIn(AreaI screenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSymbolsIn(screenPoint);
    }

    public final long getSymbolsCount() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSymbolsCount();
    }

    public final boolean isSymbolsUpdateSuspended() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isSymbolsUpdateSuspended();
    }

    public final boolean isSymbolsLoadingActive() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isSymbolsLoadingActive();
    }

    public final float getSymbolsLoadingTime() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getPreviousElapsedSymbolsLoadingTime();
    }

    public final boolean isFrameInvalidated() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isFrameInvalidated();
    }

    public final boolean suspendSymbolsUpdate() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.suspendSymbolsUpdate();
    }

    public final boolean resumeSymbolsUpdate() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.resumeSymbolsUpdate();
    }

    public final int getSymbolsUpdateInterval() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSymbolsUpdateInterval();
    }

    public final void setSymbolsUpdateInterval(int interval) {
        NativeCore.checkIfLoaded();

        _mapRenderer.setSymbolsUpdateInterval(interval);
    }

    public final void setSymbolsFade(float durationMs, double clockMs) {
        NativeCore.checkIfLoaded();

        _mapRenderer.setSymbolsFade(durationMs, clockMs);
    }

    public final boolean setMapLayerProvider(
            int layerIndex,
            IMapLayerProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapLayerProvider(layerIndex, provider);
    }

    public final boolean resetMapLayerProvider(int layerIndex) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.resetMapLayerProvider(layerIndex);
    }

    public final boolean setMapLayerConfiguration(
            int layerIndex,
            MapLayerConfiguration mapLayerConfiguration) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapLayerConfiguration(layerIndex, mapLayerConfiguration);
    }

    public final boolean setElevationConfiguration(ElevationConfiguration elevationConfiguration) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setElevationConfiguration(elevationConfiguration);
    }

    public final boolean setGridConfiguration(GridConfiguration gridConfiguration) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setGridConfiguration(gridConfiguration);
    }

    public final boolean setElevationDataProvider(IMapElevationDataProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setElevationDataProvider(provider);
    }

    public final boolean resetElevationDataProvider() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.resetElevationDataProvider();
    }

    public final boolean setMap3DObjectsProvider(IMapTiledDataProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMap3DObjectsProvider(provider);
    }

    public final boolean resetMap3DObjectsProvider() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.resetMap3DObjectsProvider();
    }

    public final boolean add3DObjectColor(PointI location31, FColorRGB color) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.add3DObjectColor(location31, color);
    }

    public final boolean remove3DObjectColor(PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.remove3DObjectColor(location31);
    }

    public final boolean removeAll3DObjectColors() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.removeAll3DObjectColors();
    }

    public final boolean setElevationScaleFactor(float scaleFactor) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setElevationScaleFactor(scaleFactor);
    }

    public final float getElevationScaleFactor() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getElevationScaleFactor();
    }

    public final boolean addSymbolsProvider(IMapTiledSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.addSymbolsProvider(provider);
    }

    public final boolean addSymbolsProvider(int subsectionIndex, IMapTiledSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.addSymbolsProvider(subsectionIndex, provider);
    }

    public final boolean addSymbolsProvider(IMapKeyedSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.addSymbolsProvider(provider);
    }

    public final boolean addSymbolsProvider(int subsectionIndex, IMapKeyedSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.addSymbolsProvider(subsectionIndex, provider);
    }

    public final boolean hasSymbolsProvider(IMapTiledSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.hasSymbolsProvider(provider);
    }

    public final boolean hasSymbolsProvider(IMapKeyedSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.hasSymbolsProvider(provider);
    }

    public final boolean removeSymbolsProvider(IMapTiledSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.removeSymbolsProvider(provider);
    }

    public final boolean removeSymbolsProvider(IMapKeyedSymbolsProvider provider) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.removeSymbolsProvider(provider);
    }

    public final boolean removeAllSymbolsProviders() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.removeAllSymbolsProviders();
    }

    public final void updateSubsection(int subsectionIndex) {
        NativeCore.checkIfLoaded();

        _mapRenderer.updateSubsection(subsectionIndex);
    }

    public final boolean setSymbolSubsectionConfiguration(
            int subsectionIndex,
            SymbolSubsectionConfiguration symbolSubsectionConfiguration) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSymbolSubsectionConfiguration(subsectionIndex, symbolSubsectionConfiguration);
    }

    public final boolean setFlatEarth(boolean flatEarth) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFlatEarth(flatEarth);
    }

    public final boolean setIgnoreTargetElevation(boolean ignore) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setIgnoreTargetElevation(ignore);
    }

    public final boolean setFieldOfView(float fieldOfView) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFieldOfView(fieldOfView);
    }

    public final boolean setVisibleDistance(float visibleDistance) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setVisibleDistance(visibleDistance);
    }

    public final boolean setDetailedDistance(float detailedDistance) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setDetailedDistance(detailedDistance);
    }

    public final boolean setSkyColor(FColorRGB color) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSkyColor(color);
    }

    public final float getAzimuth() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getAzimuth();
    }

    public final boolean setAzimuth(float azimuth, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setAzimuth(azimuth, forcedUpdate, disableUpdate);
    }

    public final boolean setAzimuth(float azimuth) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setAzimuth(azimuth);
    }

    public final float getElevationAngle() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getElevationAngle();
    }

    public final boolean setElevationAngle(float elevationAngle) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setElevationAngle(elevationAngle);
    }

    public final PointI getTarget() {
        NativeCore.checkIfLoaded();

        PointI target31 = new PointI();
        _mapRenderer.getMapTargetLocation(target31);
        return target31;
    }

    public final PointI getTargetScreenPosition() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFutureState().getFixedPixel();
    }

    public final boolean setTarget(PointI target31) {
        NativeCore.checkIfLoaded();

        if (_windowWidth > 0 && _windowHeight > 0) {
            return _mapRenderer.setMapTargetLocation(target31);
        } else {
            return _mapRenderer.setTarget(target31);
        }
    }

    public final boolean setTarget(PointI target31, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setTarget(target31, forcedUpdate, disableUpdate);
    }

    public final boolean setMapTarget(PointI screenPoint, PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapTarget(screenPoint, location31);
    }

    public final boolean setMapTarget(PointI screenPoint, PointI location31,
        boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapTarget(screenPoint, location31, forcedUpdate, disableUpdate);
    }

    public final boolean resetMapTarget() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.resetMapTarget();
    }

    public final boolean resetMapTargetPixelCoordinates(PointI screenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.resetMapTargetPixelCoordinates(screenPoint);
    }

    public final boolean setMapTargetPixelCoordinates(PointI screenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapTargetPixelCoordinates(screenPoint);
    }

    public final boolean setMapTargetPixelCoordinates(PointI screenPoint, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapTargetPixelCoordinates(screenPoint, forcedUpdate, disableUpdate);
    }

    public final boolean setMapTargetLocation(PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapTargetLocation(location31);
    }

    public final boolean setMapTargetLocation(PointI location31, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMapTargetLocation(location31, forcedUpdate, disableUpdate);
    }

    public final float getMapTargetHeightInMeters() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMapTargetHeightInMeters();
    }

    public final PointI getSecondaryTarget() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFutureState().getAimLocation31();
    }

    public final PointI getSecondaryTargetScreenPosition() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFutureState().getFixedPixel();
    }

    public final boolean setSecondaryTarget(PointI screenPoint, PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSecondaryTarget(screenPoint, location31);
    }

    public final boolean setSecondaryTarget(PointI screenPoint, PointI location31,
        boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSecondaryTarget(screenPoint, location31, forcedUpdate, disableUpdate);
    }

    public final boolean setSecondaryTargetPixelCoordinates(PointI screenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSecondaryTargetPixelCoordinates(screenPoint);
    }

    public final boolean setSecondaryTargetPixelCoordinates(PointI screenPoint, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSecondaryTargetPixelCoordinates(screenPoint, forcedUpdate, disableUpdate);
    }

    public final boolean setSecondaryTargetLocation(PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSecondaryTargetLocation(location31);
    }

    public final boolean setSecondaryTargetLocation(PointI location31, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSecondaryTargetLocation(location31, forcedUpdate, disableUpdate);
    }

    public final int getAimingActions() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getAimingActions();
    }

    public final boolean setAimingActions(int actionBits) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setAimingActions(actionBits);
    }

    public final float getFlatZoom() {
        NativeCore.checkIfLoaded();

        float visualZoom = getFlatVisualZoom();
        float zoomFloatPart = visualZoom >= 1.0f ? visualZoom - 1.0f : (visualZoom - 1.0f) * 2.0f;
        return getFlatZoomLevel().ordinal() + zoomFloatPart;
    }

    public final boolean setFlatZoom(float zoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFlatZoom(zoom);
    }

    public final boolean setZoom(float zoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setZoom(zoom);
    }

    public final boolean setFlatZoom(ZoomLevel zoomLevel, float visualZoom, boolean forcedUpdate, boolean disableUpdate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFlatZoom(zoomLevel, visualZoom, forcedUpdate, disableUpdate);
    }

    public final boolean setFlatZoom(ZoomLevel zoomLevel, float visualZoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFlatZoom(zoomLevel, visualZoom);
    }

    public final float getZoom() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getZoom();
    }

    public final boolean setZoom(ZoomLevel zoomLevel, float visualZoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setZoom(zoomLevel, visualZoom);
    }

    public final ZoomLevel getZoomLevel() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getZoomLevel();
    }

    public final ZoomLevel getFlatZoomLevel() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFutureState().getZoomLevel();
    }

    public final boolean setFlatZoomLevel(ZoomLevel zoomLevel) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFlatZoomLevel(zoomLevel);
    }

    public final boolean setZoomLevel(ZoomLevel zoomLevel) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setZoomLevel(zoomLevel);
    }

    public final float getVisualZoom() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getVisualZoom();
    }

    public final float getFlatVisualZoom() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getFutureState().getVisualZoom();
    }

    public final boolean setFlatVisualZoom(float visualZoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFlatVisualZoom(visualZoom);
    }

    public final boolean setVisualZoom(float visualZoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setVisualZoom(visualZoom);
    }

    public final boolean setVisualZoomShift(float visualZoomShift) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setVisualZoomShift(visualZoomShift);
    }

    public final boolean restoreFlatZoom(float heightInMeters) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.restoreFlatZoom(heightInMeters);
    }

    public final boolean setStubsStyle(MapStubStyle style) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setStubsStyle(style);
    }

    public final boolean setBackgroundColor(FColorRGB color) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setBackgroundColor(color);
    }

    public final boolean setFogColor(FColorRGB color) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setFogColor(color);
    }

    public final boolean setMyLocationCircleColor(FColorARGB color) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMyLocationColor(color);
    }

    public final boolean setMyLocationCirclePosition(PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMyLocation31(location31);
    }

    public final boolean setMyLocationCircleRadius(float radiusInMeters) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMyLocationRadiusInMeters(radiusInMeters);
    }

    public final boolean setMyLocationSectorDirection(float directionAngle) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMyDirection(directionAngle);
    }

    public final boolean setMyLocationSectorRadius(float radius) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMyDirectionRadius(radius);
    }

    public final boolean setSymbolsOpacity(float opacityFactor) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSymbolsOpacity(opacityFactor);
    }

    public final float getSymbolsOpacity() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSymbolsOpacity();
    }

    public final boolean hitSurface() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.hitSurface();
    }

    public final boolean set3DBuildingsAlpha(float alpha) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.set3DBuildingsAlpha(alpha);
    }

    public final float get3DBuildingsAlpha() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.get3DBuildingsAlpha();
    }

    public final boolean set3DBuildingsDetalization(int detalization) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.set3DBuildingsDetalization(detalization);
    }

    public final int get3DBuildingsDetalization() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.get3DBuildingsDetalization();
    }

    public final boolean castShadows(boolean enableShadows) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.castShadows(enableShadows);
    }

    public final boolean setSunAngle(float sunAngle) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSunAngle(sunAngle);
    }

    public final boolean setSunAzimuth(float sunAzimuth) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSunAzimuth(sunAzimuth);
    }

    public final boolean setSunTime(long sunTime) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setSunTime(sunTime);
    }

    public final boolean setDateTime(long dateTime) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setDateTime(dateTime);
    }

    public final boolean changeTimePeriod() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.changeTimePeriod();
    }

    public final MapRendererDebugSettings getDebugSettings() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getDebugSettings();
    }

    public final void setDebugSettings(MapRendererDebugSettings debugSettings) {
        NativeCore.checkIfLoaded();

        _mapRenderer.setDebugSettings(debugSettings);
    }

    public final float getMinZoomLevel() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMinZoomLevel();
    }

    public final float getMaxZoomLevel() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMaxZoomLevel();
    }

    public final boolean setMinZoomLevel(ZoomLevel zoomLevel) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMinZoomLevel(zoomLevel);
    }

    public final boolean setMaxZoomLevel(ZoomLevel zoomLevel) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.setMaxZoomLevel(zoomLevel);
    }

    public final ZoomLevel getMinimalZoomLevelsRangeLowerBound() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMinimalZoomLevelsRangeLowerBound();
    }

    public final ZoomLevel getMinimalZoomLevelsRangeUpperBound() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMinimalZoomLevelsRangeUpperBound();
    }

    public final ZoomLevel getMaximalZoomLevelsRangeLowerBound() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMaximalZoomLevelsRangeLowerBound();
    }

    public final ZoomLevel getMaximalZoomLevelsRangeUpperBound() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMaximalZoomLevelsRangeUpperBound();
    }

    public final boolean getLocationFromScreenPoint(PointD screenPoint, PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getLocationFromScreenPoint(screenPoint, location31);
    }

    public final boolean getLocationFromScreenPoint(PointI screenPoint, PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getLocationFromScreenPoint(screenPoint, location31);
    }

    public final boolean getLocationFromElevatedPoint(PointI screenPoint, PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getLocationFromElevatedPoint(screenPoint, location31);
    }

    public final float getHeightAndLocationFromElevatedPoint(PointI screenPoint, PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getHeightAndLocationFromElevatedPoint(screenPoint, location31);
    }

    public final float getSurfaceZoomAfterPinch(
        PointI firstLocation31, float firstHeigthInMeters, PointI firstScreenPoint,
        PointI secondLocation31, float secondHeightInMeters, PointI secondScreenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSurfaceZoomAfterPinch(
            firstLocation31, firstHeigthInMeters, firstScreenPoint,
            secondLocation31, secondHeightInMeters, secondScreenPoint
        );
    }

    public final float getSurfaceZoomAfterPinchWithParams(
        PointI fixedLocation31, float surfaceZoom, float azimuth,
        PointI firstLocation31, float firstHeightInMeters, PointI firstScreenPoint,
        PointI secondLocation31, float secondHeightInMeters, PointI secondScreenPoint) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getSurfaceZoomAfterPinchWithParams(
            fixedLocation31, surfaceZoom, azimuth,
            firstLocation31, firstHeightInMeters, firstScreenPoint,
            secondLocation31, secondHeightInMeters, secondScreenPoint
        );
    }

    public final boolean getZoomAndRotationAfterPinch(
                                            PointI firstLocation31, float firstHeightInMeters, PointI firstPoint,
                                            PointI secondLocation31, float secondHeightInMeters, PointI secondPoint,
                                            PointD zoomAndRotate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getZoomAndRotationAfterPinch(firstLocation31, firstHeightInMeters, firstPoint,
                secondLocation31, secondHeightInMeters, secondPoint, zoomAndRotate);
    }

    public final boolean getTiltAndRotationAfterMove(
                                            PointI firstLocation31, float firstHeightInMeters, PointI firstPoint,
                                            PointI secondLocation31, float secondHeightInMeters, PointI secondPoint,
                                            PointD tiltAndRotate) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getTiltAndRotationAfterMove(firstLocation31, firstHeightInMeters, firstPoint,
                secondLocation31, secondHeightInMeters, secondPoint, tiltAndRotate);
    }

    public final float getLocationHeightInMeters(PointI location31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getLocationHeightInMeters(location31);
    }

    public final float getMapTargetDistance(PointI location31, boolean checkOffScreen) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMapTargetDistance(location31, checkOffScreen);
    }

    public final float getCameraHeightInMeters() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getCameraHeightInMeters();
    }

    public final int getTileZoomOffset() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getTileZoomOffset();
    }

    public final boolean getScreenPointFromLocation(PointI location31, PointI outScreenPoint, boolean checkOffScreen) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.obtainScreenPointFromPosition(location31, outScreenPoint, checkOffScreen);
    }

    public final boolean getElevatedPointFromLocation(PointI location31, PointI outScreenPoint, boolean checkOffScreen) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.obtainElevatedPointFromPosition(location31, outScreenPoint, checkOffScreen);
    }

    public final AreaI getVisibleBBox31() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getVisibleBBox31();
    }

    public final boolean isPositionVisible(PointI position31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isPositionVisible(position31);
    }

    public final boolean isPathVisible(QVectorPointI path31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isPathVisible(path31);
    }

    public final boolean isAreaVisible(AreaI area31) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isAreaVisible(area31);
    }

    public final boolean isTileVisible(int tileX, int tileY, int zoom) {
        NativeCore.checkIfLoaded();

        return _mapRenderer.isTileVisible(tileX, tileY, zoom);
    }

    public final double getTileSizeInMeters() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getTileSizeInMeters();
    }

    public final double getPixelsToMetersScaleFactor() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getPixelsToMetersScaleFactor();
    }

    public final double getTileSizeOnScreenInPixels() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getTileSizeOnScreenInPixels();
    }

    public final int getMaxMissingDataZoomShift() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMaxMissingDataZoomShift();
    }

    public final int getMaxMissingDataUnderZoomShift() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getMaxMissingDataUnderZoomShift();
    }

    public final int getHeixelsPerTileSide() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getHeixelsPerTileSide();
    }

    public final int getElevationDataTileSize() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getElevationDataTileSize();
    }

    public final void dumpResourcesInfo() {
        NativeCore.checkIfLoaded();

        _mapRenderer.dumpResourcesInfo();
    }

    public final boolean enableFrameReader() {
        if (_frameReadingMode || _byteBuffer != null) {
            return true;
        } else if (_windowWidth > 0 && _windowHeight > 0) {
            synchronized (eglThread) {
                _byteBuffer = ByteBuffer.allocateDirect(_windowWidth * _windowHeight * 4);
                _renderingResultIsReady = false;
            }
            _frameReadingMode = true;
            return true;
        }
        return false;
    }

    public final void disableFrameReader() {
        if (_frameReadingMode) {
            synchronized (eglThread) {
                _byteBuffer = null;
            }
            _frameReadingMode = false;
        }
    }

    public final boolean isRenderingActive() {
        return _isRenderingActive;
    }

    public final int getMaximumFrameRate() {
        return _maxFrameRate;
    }

    public final void setMaximumFrameRate(int maximumFramesPerSecond) {
        _maxFrameRate = maximumFramesPerSecond;
        _maxFrameTime = maximumFramesPerSecond <= 0 ? 0 : Math.round(1000.0f / (float) maximumFramesPerSecond);
    }

    public final float getBasicThreadsCPULoad() {
        NativeCore.checkIfLoaded();

        return _mapRenderer.getBasicThreadsCPULoad();
    }

    public final float getFrameRate() {
        return _frameRate;
    }

    public final float getIdleTimePart() {
        return _frameIdleTime;
    }

    public final float getGPUWaitTimePart() {
        return _frameGPUWaitTime;
    }

    public final float getFrameRateLast1K() {
        return _frameRateLast1K;
    }

    public final float getIdleTimePartLast1K() {
        return _frameIdleTimeLast1K;
    }

    public final float getGPUWaitTimePartLast1K() {
        return _frameGPUWaitTimeLast1K;
    }

    public final void resumeMapAnimation() {
        synchronized (_mapRenderer) {
            _mapAnimationStartTime = SystemClock.uptimeMillis();
            _mapAnimationFinished = false;
            if (_mapAnimator != null) {
                _mapAnimator.resume();
            }
        }
    }

    public final boolean isMapAnimationPaused() {
        boolean result = true;
        synchronized (_mapRenderer) {
            if (_mapAnimator != null) {
                result = _mapAnimator.isPaused();
            }
        }
        return result;
    }

    public final void pauseMapAnimation() {
        synchronized (_mapRenderer) {
            if (_mapAnimator != null) {
                _mapAnimator.pause();
            }
        }
    }

    public final void stopMapAnimation() {
        synchronized (_mapRenderer) {
            if (_mapAnimator != null) {
                _mapAnimator.pause();
                _mapAnimator.getAllAnimations();
            }
        }
    }

    public final boolean isMapAnimationFinished() {
        return _mapAnimationFinished;
    }

    public final void resumeMapMarkersAnimation() {
        synchronized (_mapRenderer) {
            _mapMarkersAnimationStartTime = SystemClock.uptimeMillis();
            _mapMarkersAnimationFinished = false;
            if (_mapMarkersAnimator != null) {
                _mapMarkersAnimator.resume();
            }
        }
    }

    public final boolean isMapMarkersAnimationPaused() {
        boolean result = true;
        synchronized (_mapRenderer) {
            if (_mapMarkersAnimator != null) {
                result = _mapMarkersAnimator.isPaused();
            }
        }
        return result;
    }

    public final void pauseMapMarkersAnimation() {
        synchronized (_mapRenderer) {
            if (_mapMarkersAnimator != null) {
                _mapMarkersAnimator.pause();
            }
        }
    }

    public final void stopMapMarkersAnimation() {
        synchronized (_mapRenderer) {
            if (_mapMarkersAnimator != null) {
                _mapMarkersAnimator.pause();
                _mapMarkersAnimator.getAllAnimations();
            }
        }
    }

    public final boolean isMapMarkersAnimationFinished() {
        return _mapMarkersAnimationFinished;
    }

    public static String getEglErrorString(int error) {
        switch (error) {
            case EGL10.EGL_SUCCESS:
                return "EGL_SUCCESS";
            case EGL10.EGL_NOT_INITIALIZED:
                return "EGL_NOT_INITIALIZED";
            case EGL10.EGL_BAD_ACCESS:
                return "EGL_BAD_ACCESS";
            case EGL10.EGL_BAD_ALLOC:
                return "EGL_BAD_ALLOC";
            case EGL10.EGL_BAD_ATTRIBUTE:
                return "EGL_BAD_ATTRIBUTE";
            case EGL10.EGL_BAD_CONFIG:
                return "EGL_BAD_CONFIG";
            case EGL10.EGL_BAD_CONTEXT:
                return "EGL_BAD_CONTEXT";
            case EGL10.EGL_BAD_CURRENT_SURFACE:
                return "EGL_BAD_CURRENT_SURFACE";
            case EGL10.EGL_BAD_DISPLAY:
                return "EGL_BAD_DISPLAY";
            case EGL10.EGL_BAD_MATCH:
                return "EGL_BAD_MATCH";
            case EGL10.EGL_BAD_NATIVE_PIXMAP:
                return "EGL_BAD_NATIVE_PIXMAP";
            case EGL10.EGL_BAD_NATIVE_WINDOW:
                return "EGL_BAD_NATIVE_WINDOW";
            case EGL10.EGL_BAD_PARAMETER:
                return "EGL_BAD_PARAMETER";
            case EGL10.EGL_BAD_SURFACE:
                return "EGL_BAD_SURFACE";
            case EGL11.EGL_CONTEXT_LOST:
                return "EGL_CONTEXT_LOST";
            default:
                return "0x" + Integer.toHexString(error);
        }
    }

    public static boolean isMSAASupported() {
        EGL10 egl = (EGL10) EGLContext.getEGL();
        EGLDisplay display = egl.eglGetDisplay(EGL10.EGL_DEFAULT_DISPLAY);

        if (display == EGL10.EGL_NO_DISPLAY) {
            return false;
        }

        int[] version = new int[2];
        if (!egl.eglInitialize(display, version)) {
            return false;
        }

        int[] configSpec = {
            EGL10.EGL_SURFACE_TYPE, EGL10.EGL_WINDOW_BIT | EGL10.EGL_PBUFFER_BIT,
            EGL10.EGL_RED_SIZE, RED_SIZE,
            EGL10.EGL_GREEN_SIZE, GREEN_SIZE,
            EGL10.EGL_BLUE_SIZE, BLUE_SIZE,
            EGL10.EGL_ALPHA_SIZE, ALPHA_SIZE,
            EGL10.EGL_DEPTH_SIZE, DEPTH_SIZE,
            EGL10.EGL_STENCIL_SIZE, STENCIL_SIZE,
            EGL10.EGL_SAMPLE_BUFFERS, 1,
            EGL10.EGL_SAMPLES, 2,
            EGL10.EGL_RENDERABLE_TYPE, 0x0040,
            EGL10.EGL_NONE
        };

        int[] numConfig = new int[1];
        if (!egl.eglChooseConfig(display, configSpec, null, 0, numConfig)) {
            egl.eglTerminate(display);
            return false;
        }

        boolean hasMSAA = numConfig[0] > 0;
        egl.eglTerminate(display);
        return hasMSAA;
    }

    private static final int RED_SIZE = 8;
    private static final int GREEN_SIZE = 8;
    private static final int BLUE_SIZE = 8;
    private static final int ALPHA_SIZE = 0;
    private static final int DEPTH_SIZE = 24;
    private static final int STENCIL_SIZE = 8;

    private static boolean msaaEnabled = false;

    public static boolean isMSAAEnabled() {
        return msaaEnabled;
    }

    public static void setMSAAEnabled(boolean enableMSAA) {
        msaaEnabled = isMSAASupported() && enableMSAA;
    }

    private abstract class BaseConfigChooser
            implements GLSurfaceView.EGLConfigChooser {
        public BaseConfigChooser(int[] configSpec) {
            mConfigSpec = filterConfigSpec(configSpec);
        }

        public EGLConfig makeConfig(EGL10 egl, EGLDisplay display) {
            int[] num_config = new int[1];
            if (!egl.eglChooseConfig(display, mConfigSpec, null, 0, num_config)) {
                Log.e(TAG, "Failed to choose EGL config");
                return null;
            }

            int numConfigs = num_config[0];

            if (numConfigs <= 0) {
                Log.e(TAG, "No EGL configs match specified requirements");
                return null;
            }

            EGLConfig[] configs = new EGLConfig[numConfigs];
            if (!egl.eglChooseConfig(display, mConfigSpec, configs, numConfigs, num_config)) {
                Log.e(TAG, "Failed to choose suitable EGL configs");
                return null;
            }
            EGLConfig config = chooseConfig(egl, display, configs);
            if (config == null) {
                Log.e(TAG, "Failed to choose required EGL config");
            }
            return config;
        }

        public EGLConfig chooseConfig(EGL10 egl, EGLDisplay display) {
            Log.v(TAG, "ComponentSizeChooser.chooseConfig()...");
            synchronized (eglThread) {
                eglThread.startAndCompleteOperation(EGLThreadOperation.CHOOSE_CONFIG);
            }
            return makeConfig(egl, display);
        }

        abstract EGLConfig chooseConfig(EGL10 egl, EGLDisplay display,
                                        EGLConfig[] configs);

        protected int[] mConfigSpec;

        private int[] filterConfigSpec(int[] configSpec) {
            /* We know none of the subclasses define EGL_RENDERABLE_TYPE.
             * And we know the configSpec is well formed.
             */
            int len = configSpec.length;
            int[] newConfigSpec = new int[len + 2];
            System.arraycopy(configSpec, 0, newConfigSpec, 0, len-1);
            newConfigSpec[len-1] = EGL10.EGL_RENDERABLE_TYPE;
            newConfigSpec[len] = 0x0040; /* EGL_OPENGL_ES3_BIT_KHR */
            newConfigSpec[len+1] = EGL10.EGL_NONE;
            return newConfigSpec;
        }
    }

    /**
     * Choose a configuration with exactly the specified r,g,b,a sizes,
     * and at least the specified depth and stencil sizes.
     */
    private class ComponentSizeChooser extends BaseConfigChooser {
        public ComponentSizeChooser(int redSize, int greenSize, int blueSize,
                                    int alphaSize, int depthSize, int stencilSize) {
            super(new int[] {
                    EGL10.EGL_SURFACE_TYPE, EGL10.EGL_WINDOW_BIT | EGL10.EGL_PBUFFER_BIT,
                    EGL10.EGL_RED_SIZE, redSize,
                    EGL10.EGL_GREEN_SIZE, greenSize,
                    EGL10.EGL_BLUE_SIZE, blueSize,
                    EGL10.EGL_ALPHA_SIZE, alphaSize,
                    EGL10.EGL_DEPTH_SIZE, depthSize,
                    EGL10.EGL_STENCIL_SIZE, stencilSize,
                    EGL10.EGL_NONE});
            mValue = new int[1];
            mRedSize = redSize;
            mGreenSize = greenSize;
            mBlueSize = blueSize;
            mAlphaSize = alphaSize;
            mDepthSize = depthSize;
            mStencilSize = stencilSize;
        }

        @Override
        public EGLConfig chooseConfig(EGL10 egl, EGLDisplay display,
                                      EGLConfig[] configs) {
            EGLConfig bestMSAA4xConfig = null;
            EGLConfig bestOtherMSAAConfig = null;
            EGLConfig bestNonMSAAConfig = null;
            int maxOtherMSAASamples = -1;

            for (EGLConfig config : configs) {
                int depth = findConfigAttrib(egl, display, config, EGL10.EGL_DEPTH_SIZE, 0);
                int stencil = findConfigAttrib(egl, display, config, EGL10.EGL_STENCIL_SIZE, 0);
                if (depth < mDepthSize || stencil < mStencilSize) {
                    continue;
                }

                int red = findConfigAttrib(egl, display, config, EGL10.EGL_RED_SIZE, 0);
                int green = findConfigAttrib(egl, display, config, EGL10.EGL_GREEN_SIZE, 0);
                int blue = findConfigAttrib(egl, display, config, EGL10.EGL_BLUE_SIZE, 0);
                int alpha = findConfigAttrib(egl, display, config, EGL10.EGL_ALPHA_SIZE, 0);
                if (red != mRedSize || green != mGreenSize || blue != mBlueSize || alpha != mAlphaSize) {
                    continue;
                }

                int sampleBuffers = findConfigAttrib(egl, display, config, EGL10.EGL_SAMPLE_BUFFERS, 0);
                int samples = findConfigAttrib(egl, display, config, EGL10.EGL_SAMPLES, 0);

                if (sampleBuffers == 1 && samples >= 2) {
                    if (samples == 4) {
                        // Prefer 4x MSAA
                        bestMSAA4xConfig = config;
                    } else {
                        // Other MSAA levels
                        if (samples > maxOtherMSAASamples) {
                            bestOtherMSAAConfig = config;
                            maxOtherMSAASamples = samples;
                        }
                    }
                } else if (sampleBuffers == 0) {
                    bestNonMSAAConfig = config;
                }
            }

            if (isMSAAEnabled()) {
                return bestMSAA4xConfig != null ? bestMSAA4xConfig :
                       bestOtherMSAAConfig != null ? bestOtherMSAAConfig :
                       bestNonMSAAConfig;
            } else {
                return bestNonMSAAConfig != null ? bestNonMSAAConfig :
                       bestOtherMSAAConfig != null ? bestOtherMSAAConfig :
                       bestMSAA4xConfig;
            }
        }

        private int findConfigAttrib(EGL10 egl, EGLDisplay display,
                                     EGLConfig config, int attribute, int defaultValue) {

            if (egl.eglGetConfigAttrib(display, config, attribute, mValue)) {
                return mValue[0];
            }
            return defaultValue;
        }

        private int[] mValue;
        // Subclasses can adjust these values:
        protected int mRedSize;
        protected int mGreenSize;
        protected int mBlueSize;
        protected int mAlphaSize;
        protected int mDepthSize;
        protected int mStencilSize;
    }

    private class WindowSurfaceFactory implements GLSurfaceView.EGLWindowSurfaceFactory {

        public WindowSurfaceFactory() {
            dummySurfaceAttributes = new int[] {
                EGL10.EGL_WIDTH, 1,
                EGL10.EGL_HEIGHT, 1,
                EGL10.EGL_NONE
            };
        }

        public EGLSurface createWindowSurface(EGL10 egl, EGLDisplay display, EGLConfig config, Object nativeWindow) {
            Log.v(TAG, "WindowSurfaceFactory.createWindowSurface()...");
            synchronized (eglThread) {
                eglThread.nativeWindow = nativeWindow;
                eglThread.startAndCompleteOperation(EGLThreadOperation.CREATE_WINDOW_SURFACE);
            }

            // Create dummy surface
            EGLSurface result = null;
            try {
                result = egl.eglCreatePbufferSurface(display, config, dummySurfaceAttributes);
            } catch (IllegalArgumentException e) {
                Log.e(TAG, "Failed to create dummy window surface", e);
            }
            return result;
        }

        public void destroySurface(EGL10 egl, EGLDisplay display, EGLSurface surface) {
            Log.v(TAG, "WindowSurfaceFactory.destroySurface()...");
            egl.eglDestroySurface(display, surface);
            synchronized (eglThread) {
                eglThread.startAndCompleteOperation(EGLThreadOperation.DESTROY_SURFACE);
            }
        }

        private int[] dummySurfaceAttributes;
    }

    private class PixelbufferSurfaceFactory implements GLSurfaceView.EGLWindowSurfaceFactory {

        public PixelbufferSurfaceFactory(int width, int height) {
            surfaceWidth = width;
            surfaceHeight = height;
            dummySurfaceAttributes = new int[] {
                EGL10.EGL_WIDTH, 1,
                EGL10.EGL_HEIGHT, 1,
                EGL10.EGL_NONE
            };
        }

        public EGLSurface createWindowSurface(EGL10 egl, EGLDisplay display, EGLConfig config, Object nativeWindow) {
            Log.v(TAG, "PixelbufferSurfaceFactory.createWindowSurface()...");
            synchronized (eglThread) {
                eglThread.surfaceWidth = surfaceWidth;
                eglThread.surfaceHeight = surfaceHeight;
                eglThread.startAndCompleteOperation(EGLThreadOperation.CREATE_PIXELBUFFER_SURFACE);
            }

            // Create dummy surface
            EGLSurface result = null;
            try {
                result = egl.eglCreatePbufferSurface(display, config, dummySurfaceAttributes);
            } catch (IllegalArgumentException e) {
                Log.e(TAG, "Failed to create dummy window surface", e);
            }
            return result;
        }

        public void destroySurface(EGL10 egl, EGLDisplay display, EGLSurface surface) {
            Log.v(TAG, "PixelbufferSurfaceFactory.destroySurface()...");
            egl.eglDestroySurface(display, surface);
            synchronized (eglThread) {
                eglThread.startAndCompleteOperation(EGLThreadOperation.DESTROY_SURFACE);
            }
        }

        private int surfaceWidth;
        private int surfaceHeight;
        private int[] dummySurfaceAttributes;
    }

    /**
     * EGL context factory
     * <p/>
     * Implements creation of main and GPU-worker contexts along with needed resources
     */
    private final class EGLContextFactory implements GLSurfaceView.EGLContextFactory {

        public EGLContext createContext(EGL10 egl, EGLDisplay display, EGLConfig config) {
            Log.v(TAG, "EGLContextFactory.createContext()...");

            if (isSuspended && !isReinitializing) {
                Log.e(TAG, "No use to create contexts for moved renderer");
                return null;
            }

            // In case context is created while rendering is initialized, release it first
            if (!isReinitializing && _mapRenderer != null && _mapRenderer.isRenderingInitialized()) {
                Log.v(TAG, "Rendering is still initialized during context creation, force releasing it!");

                // Since there's no more context, where previous resources were created,
                // they are lost. Forcibly release rendering
                releaseRendering();
            }

            if (config == null) {
                return null;
            }

            synchronized (eglThread) {
                eglThread.startAndCompleteOperation(EGLThreadOperation.CREATE_CONTEXTS);
            }

            // Create dummy EGL context for GLSurfaceView only
            EGLContext dummyContext;
            try {
                dummyContext = egl.eglCreateContext(
                        display,
                        config,
                        EGL10.EGL_NO_CONTEXT,
                        eglThread.contextAttributes);
            } catch (Exception e) {
                Log.e(TAG, "Failed to create dummy EGL context", e);
                return null;
            }
            if (dummyContext == null || dummyContext == EGL10.EGL_NO_CONTEXT) {
                Log.e(TAG, "Failed to create dummy EGL context: " + getEglErrorString(egl.eglGetError()));
                return null;
            }

            return dummyContext;
        }

        public void destroyContext(EGL10 egl, EGLDisplay display, EGLContext context) {
            Log.v(TAG, "EGLContextFactory.destroyContext()...");

            // In case context is destroyed while rendering is initialized, release it first
            if (!isSuspended && _mapRenderer != null && _mapRenderer.isRenderingInitialized()) {
                Log.v(TAG, "Rendering is still initialized during context destruction, force releasing it!");

                // Since there's no more context, where previous resources were created,
                // they are lost. Forcibly release rendering
                releaseRendering();
            }

            // Destroy dummy context
            egl.eglDestroyContext(display, context);

            if (!isSuspended) {
                synchronized (eglThread) {
                    eglThread.startAndCompleteOperation(EGLThreadOperation.DESTROY_CONTEXTS);
                }
            }
        }
    }

    /**
     * Renderer events handler
     * <p/>
     * Proxies calls to OsmAndCore::IMapRenderer
     */
    private final class RendererProxy implements GLSurfaceView.Renderer {
        public void onSurfaceCreated(GL10 gl, EGLConfig config) {
            Log.v(TAG, "RendererProxy.onSurfaceCreated()...");

            if (isSuspended && !isReinitializing) {
                return;
            }

            // New context was created, but rendering was initialized before,
            // so, release rendering to allow it to initialize on next
            // call to onSurfaceChanged
            if (!isReinitializing && _mapRenderer != null && _mapRenderer.isRenderingInitialized()) {
                Log.v(TAG, "Release rendering due to context recreation");
                releaseRendering();
            }
        }

        public void onSurfaceChanged(GL10 gl, int width, int height) {
            Log.v(TAG, "RendererProxy.onSurfaceChanged()...");

            if (isSuspended && !isReinitializing) {
                return;
            }

            // Set new "window" size and viewport that covers entire "window"
            _windowWidth = width;
            _windowHeight = height;
            if (_mapRenderer != null) {
                _mapRenderer.setWindowSize(new PointI(width, height));
                _mapRenderer.setViewport(new AreaI(new PointI(0, 0), new PointI(width, height)));
                _mapRenderer.setFlip(!_inWindow);
            }

            // Setup rendering options
            if (_mapRenderer != null && !_mapRenderer.isRenderingInitialized()) {
                if (eglThread.gpuWorkerContext != null && eglThread.gpuWorkerFakeSurface != null) {
                    setupOptions.setGpuWorkerThreadEnabled(true);
                    setupOptions.setGpuWorkerThreadPrologue(_gpuWorkerThreadPrologue.getBinding());
                    setupOptions.setGpuWorkerThreadEpilogue(_gpuWorkerThreadEpilogue.getBinding());
                } else {
                    setupOptions.setGpuWorkerThreadEnabled(false);
                    setupOptions.setGpuWorkerThreadPrologue(null);
                    setupOptions.setGpuWorkerThreadEpilogue(null);
                }
                pinRenderRequestCallback();
                pinGpuWorkerCallbacks();
                setupOptions.setFrameUpdateRequestCallback(_renderRequestCallback.getBinding());
                _mapRenderer.setup(setupOptions);
            }

            // In case rendering is not initialized or just needs to be reinitialized, initialize it
            // (happens when surface is created for the first time, or recreated)
            if (_mapRenderer != null && (isReinitializing || !_mapRenderer.isRenderingInitialized())) {
                Log.v(TAG, "Rendering is initializing...");
                boolean ok = false;
                synchronized (eglThread) {
                    eglThread.ok = false;
                    eglThread.mapRenderer = _mapRenderer;
                    eglThread.surfaceWidth = width;
                    eglThread.surfaceHeight = height;
                    eglThread.startAndCompleteOperation(EGLThreadOperation.INITIALIZE_RENDERING);
                    ok = eglThread.ok;
                }
                if (ok) {
                    _exportableMapRenderer = _mapRenderer;
                    if (isReinitializing) {
                        isReinitializing = false;
                        isSuspended = false;
                    }
                    _frameStartTime = SystemClock.uptimeMillis();
                    _frameRenderTime = 0;
                    Log.v(TAG, "Rendering is initialized successfully");
                } else {
                    _exportableMapRenderer = null;
                    isReinitializing = false;
                    Log.e(TAG, "Failed to initialize rendering");
                }
                isInitializing = false;
            }
        }

        public void onDrawFrame(GL10 gl) {
            // In case rendering was not ready yet, don't do anything
            if (isSuspended || _mapRenderer == null || !_mapRenderer.isRenderingInitialized()) {
                Log.w(TAG, "Can't draw a frame: renderer either suspended or isn't yet initialized");
                return;
            }

            long waitTime = _frameGPUFinishTime + _mapRenderer.getWaitTime();

            long currTime = SystemClock.uptimeMillis();

            _frameTotalTime = Math.max(currTime - _frameStartTime, 1);
            _frameStartTime = currTime;
            _frameIdleTime = (float) (_frameTotalTime - _frameRenderTime) / (float) _frameTotalTime;
            _frameGPUWaitTime = (float) waitTime / (float) _frameTotalTime;
            _frameIdleTimeLast1K = _frameIdleTimeLast1K > 0.0 ? (_frameIdleTimeLast1K * 999.0f + _frameIdleTime) / 1000.0f : _frameIdleTime;
            _frameGPUWaitTimeLast1K = _frameGPUWaitTimeLast1K > 0.0 ? (_frameGPUWaitTimeLast1K * 999.0f + _frameGPUWaitTime) / 1000.0f : _frameGPUWaitTime;

            _mapAnimationFinished = _mapAnimator.update((currTime - _mapAnimationStartTime) / 1000f);
            _mapAnimationStartTime = currTime;
            _mapMarkersAnimationFinished = _mapMarkersAnimator.update((currTime - _mapMarkersAnimationStartTime) / 1000f);
            _mapMarkersAnimationStartTime = currTime;

            for (MapRendererViewListener listener : listeners) {
                listener.onUpdateFrame(MapRendererView.this);
            }

            long preFlushTime;
            synchronized (eglThread) {
                eglThread.mapRenderer = _mapRenderer;
                eglThread.byteBuffer = _byteBuffer;
                eglThread.renderingResultIsReady = false;
                eglThread.startAndCompleteOperation(EGLThreadOperation.RENDER_FRAME);
                if (eglThread.renderingResultIsReady) {
                    _renderingResultIsReady = true;
                }
                preFlushTime = eglThread.preFlushTime;
            }

            frameId++;

            if (!_frameReadingMode && _byteBuffer != null) {
                for (MapRendererViewListener listener : listeners) {
                    listener.onFrameReady(MapRendererView.this);
                }
            }

            long postRenderTime = SystemClock.uptimeMillis();

            _frameGPUFinishTime = postRenderTime - preFlushTime;
            _frameRenderTime = Math.max(postRenderTime - _frameStartTime, 1);
            _frameRate = 1000.0f / (float) _frameRenderTime;
            _frameRateLast1K =
                _frameRateLast1K > 0.0 ? (_frameRateLast1K * 999.0f + _frameRate) / 1000.0f : _frameRate;

            if (_maxFrameRate > 0) {
                long extraTime = _maxFrameTime - _frameRenderTime;
                if (extraTime > 0) {
                    try {
                        Thread.sleep(extraTime);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                    }
                }
            }
        }
    }

    /**
     * Callback handler to request frame render
     */
    private class RenderRequestCallback
            extends MapRendererSetupOptions.IFrameUpdateRequestCallback {
        @Override
        public void method(IMapRenderer mapRenderer) {
            // Renderer may request a frame before the rendering view is started, for example while
            // the renderer is being handed over to a view of a paused activity: in that case
            // setupRenderer() creates the rendering view, but leaves it without a renderer until
            // handleOnResume(). Nothing may be thrown into the native caller either: an exception
            // thrown out of a director method terminates the process.
            try {
                if (isViewStarted && !isSuspended && _renderingView != null) {
                    _renderingView.requestRender();
                }
            } catch (Throwable e) {
                Log.e(TAG, "Failed to request a frame", e);
            }
        }
    }


    /**
     * GPU-worker thread prologue
     */
    private class GpuWorkerThreadPrologue
            extends MapRendererSetupOptions.IGpuWorkerThreadPrologue {
        @Override
        public void method(IMapRenderer mapRenderer) {
            EGLThread eglThread = MapRendererView.this.eglThread;
            if (eglThread == null) {
                Log.e(TAG, "EGL thread is missing");
                return;
            }

            if (eglThread.display == null) {
                Log.e(TAG, "EGL display is missing");
                return;
            }

            if (eglThread.gpuWorkerContext == null) {
                Log.e(TAG, "GPU-worker context is missing");
                return;
            }

            if (eglThread.gpuWorkerFakeSurface == null) {
                Log.e(TAG, "GPU-worker surface is missing");
                return;
            }

            // Get EGL interface
            EGL10 egl = (EGL10) EGLContext.getEGL();
            if (egl == null) {
                Log.e(TAG, "Failed to obtain EGL interface");
                return;
            }

            try {
                if (!egl.eglMakeCurrent(
                        eglThread.display,
                        eglThread.gpuWorkerFakeSurface,
                        eglThread.gpuWorkerFakeSurface,
                        eglThread.gpuWorkerContext)) {
                    Log.e(TAG, "Failed to set GPU-worker EGL context active: " +
                            getEglErrorString(egl.eglGetError()));
                }
            } catch (Exception e) {
                Log.e(TAG, "Failed to set GPU-worker EGL context active", e);
            }
        }
    }

    /**
     * GPU-worker thread epilogue
     */
    private class GpuWorkerThreadEpilogue
            extends MapRendererSetupOptions.IGpuWorkerThreadEpilogue {
        @Override
        public void method(IMapRenderer mapRenderer) {
            // Get EGL interface
            EGL10 egl = (EGL10) EGLContext.getEGL();
            if (egl == null) {
                Log.e(TAG, "Failed to obtain EGL interface");
                return;
            }

            try {
                if (!egl.eglWaitGL()) {
                    Log.e(TAG, "Failed to wait for GPU-worker EGL context: " +
                            getEglErrorString(egl.eglGetError()));
                }
            } catch (Exception e) {
                Log.e(TAG, "Failed to wait for GPU-worker EGL context", e);
            }

            try {
                EGLDisplay display = egl.eglGetCurrentDisplay();
                if (display != EGL10.EGL_NO_DISPLAY && !egl.eglMakeCurrent(
                        display, EGL10.EGL_NO_SURFACE, EGL10.EGL_NO_SURFACE, EGL10.EGL_NO_CONTEXT)) {
                    Log.e(TAG, "Failed to release GPU-worker EGL context: " +
                            getEglErrorString(egl.eglGetError()));
                }
            } catch (Exception e) {
                Log.e(TAG, "Failed to release GPU-worker EGL context", e);
            }
        }
    }

    public interface IMapRendererSetupOptionsConfigurator {
        void configureMapRendererSetupOptions(MapRendererSetupOptions mapRendererSetupOptions);
    }

    public class RenderingView extends GLSurfaceView {

        public boolean isOffscreen = false;

        // Use the main queue even for offscreen views that are not attached to a window.
        private final Handler renderHandler = new Handler(Looper.getMainLooper());
        private final Object renderRequestLock = new Object();
        private boolean renderRequestsEnabled;
        private boolean renderRequestPending;

        private final Runnable renderRequest = () -> {
            synchronized (renderRequestLock) {
                renderRequestPending = false;
                if (!renderRequestsEnabled) {
                    return;
                }
            }

            // The view may have stopped or been replaced while the request was queued.
            if (_renderingView != this || !isViewStarted || isSuspended) {
                return;
            }

            try {
                RenderingView.super.requestRender();
            } catch (Throwable e) {
                Log.e(TAG, "Failed to request a frame", e);
            }
        };

        public RenderingView(Context context) {
            super(context);
        }

        @Override
        public void requestRender() {
            synchronized (renderRequestLock) {
                if (renderRequestsEnabled && !renderRequestPending) {
                    renderRequestPending = renderHandler.post(renderRequest);
                }
            }
        }

        private void setRenderRequestsEnabled(boolean enabled) {
            synchronized (renderRequestLock) {
                renderRequestsEnabled = enabled;
                if (!enabled) {
                    // Serialize cancellation with posting so workers cannot enqueue after cleanup.
                    renderHandler.removeCallbacks(renderRequest);
                    renderRequestPending = false;
                }
            }
        }

        public void initializeView(int bitmapWidth, int bitmapHeight) {
            if (isOffscreen) {
                super.surfaceCreated(null);
                super.surfaceChanged(null, 0, bitmapWidth, bitmapHeight);
            }
        }

        public void removeView() {
            if (isOffscreen) {
                super.onDetachedFromWindow();
            }
        }
    }

    private class EGLThread extends Thread {

        private EGL10 egl;
        private EGLDisplay display;
        private EGLConfig config;
        private EGLContext context;
        private EGLSurface surface;
        GL10 gl;

        protected volatile EGLContext gpuWorkerContext;
        protected volatile EGLSurface gpuWorkerFakeSurface;

        protected volatile ComponentSizeChooser configChooser;

        protected volatile Object nativeWindow;

        protected volatile int surfaceWidth;
        protected volatile int surfaceHeight;

        protected volatile IMapRenderer mapRenderer;

        protected volatile ByteBuffer byteBuffer;
        protected volatile boolean renderingResultIsReady;
        protected volatile boolean stopThread;
        protected volatile boolean isStopped;
        protected volatile boolean abandoned;

        private final int EGL_CONTEXT_CLIENT_VERSION = 0x3098;

        /**
         * EGL attributes used to initialize EGL context:
         * - EGL context must support at least OpenGLES 3.0
         */
        protected final int[] contextAttributes = {
            EGL_CONTEXT_CLIENT_VERSION, 3,
            EGL10.EGL_NONE
        };

        /**
         * EGL attributes used to initialize GPU-worker EGL surface with 1x1 pixels size
         */
        private final int[] gpuWorkerSurfaceAttributes = {
            EGL10.EGL_WIDTH, 1,
            EGL10.EGL_HEIGHT, 1,
            EGL10.EGL_NONE
        };

        public volatile EGLThreadOperation eglThreadOperation = EGLThreadOperation.NO_OPERATION;
        public volatile boolean ok;

        /**
         * Operations dispatched to the thread and completed by it, guarded by the monitor.
         * They let a caller wait for its own operation rather than for the thread to be idle
         */
        private long dispatchedOperations;
        private long completedOperations;
        public volatile long preFlushTime = SystemClock.uptimeMillis();

        public EGLThread(String name) {
            super(name);
        }

        // NOTE: It needs to be called from synchronized block
        public void startAndCompleteOperation(EGLThreadOperation operation) {
            startAndCompleteOperation(operation, 0);
        }

        /**
         * Starts an operation on the EGL thread and waits for it to be completed.
         *
         * NOTE: It needs to be called from synchronized block
         *
         * @param operation operation to be performed
         * @param timeout maximum time to wait for the operation to be completed, in
         *                milliseconds. Zero means waiting for it indefinitely, which is
         *                only safe when the calling thread is not the main one
         * @return whether the operation was completed
         */
        public boolean startAndCompleteOperation(EGLThreadOperation operation, long timeout) {
            long deadline = timeout > 0 ? SystemClock.uptimeMillis() + timeout : 0;
            // Another operation may still be in flight, since the monitor is released
            // while the EGL thread performs one. A stopped or abandoned thread is never
            // waited for: it's not going to complete anything for the caller
            while (completedOperations < dispatchedOperations) {
                if (stopThread || !awaitOperation(deadline)) {
                    return false;
                }
            }
            if (stopThread || isStopped) {
                Log.w(TAG, "Can't perform an operation on the stopped EGL thread");
                return false;
            }
            long serial = ++dispatchedOperations;
            eglThreadOperation = operation;
            notifyAll();
            while (completedOperations < serial) {
                if (stopThread || !awaitOperation(deadline)) {
                    return false;
                }
            }
            return true;
        }

        // NOTE: It needs to be called from synchronized block
        private boolean awaitOperation(long deadline) {
            long timeToWait = 0;
            if (deadline > 0) {
                timeToWait = deadline - SystemClock.uptimeMillis();
                if (timeToWait <= 0) {
                    return false;
                }
            }
            try {
                wait(timeToWait);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return false;
            }
            return true;
        }

        @Override
        public void run() {
            egl = (EGL10) EGLContext.getEGL();
            while (!stopThread) {
                EGLThreadOperation operation;
                synchronized (this) {
                    while (eglThreadOperation == EGLThreadOperation.NO_OPERATION && !stopThread) {
                        try {
                            wait();
                        } catch (InterruptedException e) {
                            Thread.currentThread().interrupt();
                        }
                    }
                    operation = eglThreadOperation;
                }
                if (operation != EGLThreadOperation.NO_OPERATION) {
                    // NOTE: An operation is performed with the monitor released, so that a
                    // caller that gave up waiting for it is able to return, instead of being
                    // blocked on the monitor until a stalled GPU driver call returns
                    switch (operation) {
                        case CHOOSE_CONFIG:
                        if (display == null) {
                            display = egl.eglGetDisplay(EGL10.EGL_DEFAULT_DISPLAY);
                            if (display == EGL10.EGL_NO_DISPLAY) {
                                Log.e(TAG, "Failed to get EGL display");
                                display = null;
                            }
                            int[] version = new int[2];
                            if(!egl.eglInitialize(display, version)) {
                                Log.e(TAG, "Failed to initialize EGL display connection");
                                display = null;
                            }
                        }
                        if (display != null && config == null) {
                            config = configChooser.makeConfig(egl, display);
                        }
                        break;

                        case CREATE_CONTEXTS:
                        // Create GPU-worker EGL context if needed
                        if (gpuWorkerContext == null) {
                            try {
                                gpuWorkerContext = egl.eglCreateContext(
                                        display,
                                        config,
                                        EGL10.EGL_NO_CONTEXT,
                                        contextAttributes);
                            } catch (Exception e) {
                                Log.e(TAG, "Failed to create GPU-worker EGL context", e);
                            }
                            if (gpuWorkerContext == null || gpuWorkerContext == EGL10.EGL_NO_CONTEXT) {
                                Log.e(TAG, "Failed to create GPU-worker EGL context: " +
                                        getEglErrorString(egl.eglGetError()));
                                gpuWorkerContext = null;
                            }
                            // Create GPU-worker EGL surface
                            if (gpuWorkerContext != null) {
                                if (gpuWorkerFakeSurface != null) {
                                    Log.w(TAG, "Previous GPU-worker EGL surface was not destroyed properly!");
                                    gpuWorkerFakeSurface = null;
                                }
                                try {
                                    gpuWorkerFakeSurface = egl.eglCreatePbufferSurface(
                                            display,
                                            config,
                                            gpuWorkerSurfaceAttributes);
                                } catch (Exception e) {
                                    Log.e(TAG, "Failed to create GPU-worker EGL surface", e);
                                    gpuWorkerFakeSurface = null;
                                }
                                if (gpuWorkerFakeSurface == null || gpuWorkerFakeSurface == EGL10.EGL_NO_SURFACE) {
                                    Log.e(TAG, "Failed to create GPU-worker EGL surface: " +
                                            getEglErrorString(egl.eglGetError()));

                                    egl.eglDestroyContext(display, gpuWorkerContext);
                                    gpuWorkerContext = null;
                                    gpuWorkerFakeSurface = null;
                                }
                            }
                        }
                        // Create main EGL context
                        if (context == null) {
                            try {
                                context = egl.eglCreateContext(
                                        display,
                                        config,
                                        gpuWorkerContext != null ? gpuWorkerContext : EGL10.EGL_NO_CONTEXT,
                                        contextAttributes);
                            } catch (Exception e) {
                                Log.e(TAG, "Failed to create main EGL context", e);
                            }
                            if (context == null || context == EGL10.EGL_NO_CONTEXT) {
                                Log.e(TAG, "Failed to create main EGL context: "
                                    + getEglErrorString(egl.eglGetError()));
                                context = null;
                            }
                        }

                        break;

                        case CREATE_WINDOW_SURFACE:
                        surface = null;
                        if (display != null && config != null) {
                            try {
                                surface = egl.eglCreateWindowSurface(display, config, nativeWindow, null);
                            } catch (IllegalArgumentException e) {
                                Log.e(TAG, "Failed to create window surface", e);
                            }
                        }
                        if (surface == null || surface == EGL10.EGL_NO_SURFACE) {
                            surface = null;
                        } else {
                            try {
                                if (!egl.eglMakeCurrent(display, surface, surface, context)) {
                                    Log.e(TAG, "Failed to set main EGL context to window active: "
                                        + getEglErrorString(egl.eglGetError()));
                                }
                            } catch (Exception e) {
                                Log.e(TAG, "Failed to set main EGL context to window active", e);
                            }
                            gl = (GL10) context.getGL();
                        }
                        break;

                        case CREATE_PIXELBUFFER_SURFACE:
                        surface = null;
                        if (display != null && config != null) {
                            int[] surfaceAttributes = new int[] {
                                EGL10.EGL_WIDTH, surfaceWidth,
                                EGL10.EGL_HEIGHT, surfaceHeight,
                                EGL10.EGL_NONE
                            };
                            try {
                                surface = egl.eglCreatePbufferSurface(display, config, surfaceAttributes);
                            } catch (IllegalArgumentException e) {
                                Log.e(TAG, "Failed to create pixelbuffer surface", e);
                            }
                        }
                        if (surface == null || surface == EGL10.EGL_NO_SURFACE) {
                            surface = null;
                        } else {
                            try {
                                if (!egl.eglMakeCurrent(display, surface, surface, context)) {
                                    Log.e(TAG, "Failed to set main EGL context to pixelbuffer active: "
                                        + getEglErrorString(egl.eglGetError()));
                                }
                            } catch (Exception e) {
                                Log.e(TAG, "Failed to set main EGL context to pixelbuffer active", e);
                            }
                            gl = (GL10) context.getGL();
                        }
                        break;

                        case INITIALIZE_RENDERING:
                        ok = mapRenderer.initializeRendering(false);
                        break;

                        case RENDER_FRAME:
                        mapRenderer.update();
                        boolean isReady = mapRenderer.prepareFrame();
                        _isRenderingActive = isReady ? mapRenderer.renderFrame() : false;
                        preFlushTime = SystemClock.uptimeMillis();
                        if (isReady) {
                            gl.glFlush();
                            if (byteBuffer != null) {
                                gl.glFinish();
                                if (_frameReadingMode) {
                                    egl.eglSwapBuffers(display, surface);
                                }
                                synchronized (byteBuffer) {
                                    byteBuffer.rewind();
                                    gl.glReadPixels(0, 0, surfaceWidth, surfaceHeight,
                                        GL10.GL_RGBA, GL10.GL_UNSIGNED_BYTE, byteBuffer);
                                    renderingResultIsReady = true;
                                }
                            } else {
                                egl.eglSwapBuffers(display, surface);
                            }
                        }
                        break;

                        case RELEASE_RENDERING:
                        _mapAnimationFinished = true;
                        _mapMarkersAnimationFinished = true;
                        mapRenderer.releaseRendering(true);
                        _isRenderingActive = false;
                        break;

                        case DESTROY_SURFACE:
                        if (display != null && surface != null) {
                            egl.eglMakeCurrent(display, EGL10.EGL_NO_SURFACE,
                                EGL10.EGL_NO_SURFACE,
                                EGL10.EGL_NO_CONTEXT);
                            egl.eglDestroySurface(display, surface);
                            surface = null;
                        }
                        break;

                        case DESTROY_CONTEXTS:
                        destroyEglResources();
                        break;
                    }
                    synchronized (this) {
                        eglThreadOperation = EGLThreadOperation.NO_OPERATION;
                        completedOperations++;
                        notifyAll();
                    }
                }
            }
            // An abandoned thread is the only owner of its EGL resources left
            destroyEglResources();
            synchronized (this) {
                isStopped = true;
                notifyAll();
            }
        }

        // NOTE: It's called from the EGL thread only
        private void destroyEglResources() {
            if (display == null) {
                return;
            }
            // Destroy rendering surface (if present)
            if (surface != null) {
                egl.eglMakeCurrent(display, EGL10.EGL_NO_SURFACE,
                    EGL10.EGL_NO_SURFACE,
                    EGL10.EGL_NO_CONTEXT);
                egl.eglDestroySurface(display, surface);
                surface = null;
            }
            // Destroy main context
            if (context != null) {
                egl.eglDestroyContext(display, context);
                context = null;
            }
            // Destroy GPU-worker EGL surface (if present)
            if (gpuWorkerFakeSurface != null) {
                egl.eglDestroySurface(display, gpuWorkerFakeSurface);
                gpuWorkerFakeSurface = null;
            }
            // Destroy GPU-worker EGL context (if present)
            if (gpuWorkerContext != null) {
                egl.eglDestroyContext(display, gpuWorkerContext);
                gpuWorkerContext = null;
            }
            // Remove EGL config
            if (config != null) {
                config = null;
            }
            // Terminate connection to EGL display
            egl.eglTerminate(display);
            display = null;
        }
    }
}
