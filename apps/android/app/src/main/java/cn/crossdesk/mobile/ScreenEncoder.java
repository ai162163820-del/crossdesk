package cn.crossdesk.mobile;

import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.nio.ByteBuffer;

/**
 * H.264 surface encoder for the Android host.
 *
 * <p>{@link android.media.projection.MediaProjection} renders straight into
 * {@link #surface()}, so frames never touch the CPU until the encoder hands back
 * a compressed access unit. Each unit is forwarded in Annex-B form with the
 * SPS/PPS prefix MiniRTC's packetizer expects: MediaCodec reports those
 * parameter sets separately (csd-0/csd-1 or a codec-config buffer), and a
 * decoder that joins mid-stream cannot decode an IDR without them.
 *
 * <p>All public methods are safe to call from the main thread; the codec itself
 * only runs on its own looper.
 */
final class ScreenEncoder {
    interface Sink {
        /** One Annex-B access unit, already prefixed with SPS/PPS when needed. */
        void onFrame(byte[] data, long ptsUs, boolean keyFrame, int width, int height);
        void onError(String message);
    }

    private static final String TAG = "CrossDeskHostEncoder";
    private static final String MIME = MediaFormat.MIMETYPE_VIDEO_AVC;
    private static final int BITRATE = 2_000_000;
    private static final int FRAME_RATE = 30;
    private static final int I_FRAME_SECONDS = 2;

    private final int width;
    private final int height;
    private final Sink sink;

    private HandlerThread thread;
    private Handler handler;
    private MediaCodec codec;
    private Surface surface;
    // SPS/PPS in Annex-B form, refreshed whenever the encoder reports new CSD.
    private byte[] parameterSets;
    // Encoders may pad to a macroblock multiple; report what they actually emit.
    private int encodedWidth;
    private int encodedHeight;
    private boolean firstFrameLogged;

    ScreenEncoder(int width, int height, Sink sink) {
        this.width = width;
        this.height = height;
        this.encodedWidth = width;
        this.encodedHeight = height;
        this.sink = sink;
    }

    Surface surface() {
        return surface;
    }

    /**
     * Starts the encoder. Must succeed before the caller creates its
     * VirtualDisplay; returns false and leaves no codec behind on failure.
     */
    boolean start() {
        thread = new HandlerThread("CrossDeskHostEncoder");
        thread.start();
        handler = new Handler(thread.getLooper());
        try {
            MediaCodec created = MediaCodec.createEncoderByType(MIME);
            MediaFormat format = MediaFormat.createVideoFormat(MIME, width, height);
            format.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                    MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            format.setInteger(MediaFormat.KEY_BIT_RATE, BITRATE);
            format.setInteger(MediaFormat.KEY_FRAME_RATE, FRAME_RATE);
            format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, I_FRAME_SECONDS);
            format.setInteger(MediaFormat.KEY_BITRATE_MODE,
                    MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR);
            // The asynchronous callback must be registered before configure().
            created.setCallback(callback, handler);
            created.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            Surface input = created.createInputSurface();
            created.start();
            codec = created;
            surface = input;
            return true;
        } catch (Exception error) {
            Log.w(TAG, "encoder start failed " + width + "x" + height, error);
            release();
            return false;
        }
    }

    void requestKeyFrame() {
        final MediaCodec current = codec;
        final Handler target = handler;
        if (current == null || target == null) return;
        target.post(() -> {
            try {
                Bundle parameters = new Bundle();
                parameters.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                current.setParameters(parameters);
            } catch (RuntimeException error) {
                Log.w(TAG, "key frame request failed", error);
            }
        });
    }

    void stop() {
        release();
    }

    private void release() {
        final MediaCodec current = codec;
        final Surface currentSurface = surface;
        final HandlerThread currentThread = thread;
        final Handler target = handler;
        codec = null;
        surface = null;
        thread = null;
        handler = null;
        parameterSets = null;
        if (target != null) {
            target.post(() -> releaseOnEncoderThread(current, currentSurface));
        } else {
            releaseOnEncoderThread(current, currentSurface);
        }
        if (currentThread != null) currentThread.quitSafely();
    }

    private void releaseOnEncoderThread(MediaCodec current, Surface input) {
        if (current != null) {
            try {
                current.stop();
            } catch (RuntimeException error) {
                Log.w(TAG, "encoder stop failed", error);
            }
            try {
                current.release();
            } catch (RuntimeException error) {
                Log.w(TAG, "encoder release failed", error);
            }
        }
        if (input != null) {
            try {
                input.release();
            } catch (RuntimeException error) {
                Log.w(TAG, "input surface release failed", error);
            }
        }
    }

    private final MediaCodec.Callback callback = new MediaCodec.Callback() {
        @Override
        public void onInputBufferAvailable(MediaCodec ignored, int index) {
            // Surface input: the encoder owns its input queue.
        }

        @Override
        public void onOutputBufferAvailable(MediaCodec source, int index,
                                            MediaCodec.BufferInfo info) {
            try {
                if (info.size > 0) {
                    ByteBuffer buffer = source.getOutputBuffer(index);
                    if (buffer != null) {
                        buffer.position(info.offset);
                        buffer.limit(info.offset + info.size);
                        byte[] data = new byte[info.size];
                        buffer.get(data);
                        deliver(data, info);
                    }
                }
            } catch (RuntimeException error) {
                Log.w(TAG, "output buffer handling failed", error);
            } finally {
                try {
                    source.releaseOutputBuffer(index, false);
                } catch (RuntimeException error) {
                    Log.w(TAG, "output buffer release failed", error);
                }
            }
        }

        @Override
        public void onError(MediaCodec source, MediaCodec.CodecException error) {
            Log.w(TAG, "encoder error", error);
            if (sink != null) sink.onError("encoder");
        }

        @Override
        public void onOutputFormatChanged(MediaCodec source, MediaFormat format) {
            // Some encoders only publish SPS/PPS here instead of a codec-config
            // buffer, so capture either shape.
            byte[] combined = annexBParameterSets(
                    format.getByteBuffer("csd-0"), format.getByteBuffer("csd-1"));
            if (combined != null) parameterSets = combined;
            if (format.containsKey(MediaFormat.KEY_WIDTH)) {
                encodedWidth = format.getInteger(MediaFormat.KEY_WIDTH);
            }
            if (format.containsKey(MediaFormat.KEY_HEIGHT)) {
                encodedHeight = format.getInteger(MediaFormat.KEY_HEIGHT);
            }
            Log.i(TAG, "output format " + encodedWidth + "x" + encodedHeight
                    + " csd=" + (combined == null ? 0 : combined.length));
        }
    };

    private void deliver(byte[] data, MediaCodec.BufferInfo info) {
        if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
            // Config buffers are not pictures; keep them as the prefix instead.
            if (data.length > 0) parameterSets = data;
            return;
        }
        final boolean keyFrame = (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
        byte[] frame = data;
        if (keyFrame && parameterSets != null && !hasSps(data)) {
            frame = new byte[parameterSets.length + data.length];
            System.arraycopy(parameterSets, 0, frame, 0, parameterSets.length);
            System.arraycopy(data, 0, frame, parameterSets.length, data.length);
        }
        if (sink != null) {
            if (!firstFrameLogged) {
                // Acceptance baseline: proves the encoder produced a decodable unit.
                firstFrameLogged = true;
                Log.i(TAG, "first frame key=" + keyFrame + " bytes=" + frame.length
                        + " pts=" + info.presentationTimeUs);
            }
            sink.onFrame(frame, info.presentationTimeUs, keyFrame, encodedWidth,
                    encodedHeight);
        }
    }

    /** Concatenates csd-0 and csd-1 (each already Annex-B) into one prefix. */
    private static byte[] annexBParameterSets(ByteBuffer first, ByteBuffer second) {
        if (first == null && second == null) return null;
        int size = (first == null ? 0 : first.remaining())
                + (second == null ? 0 : second.remaining());
        if (size == 0) return null;
        byte[] result = new byte[size];
        int offset = 0;
        if (first != null) {
            first.duplicate().get(result, offset, first.remaining());
            offset += first.remaining();
        }
        if (second != null) {
            second.duplicate().get(result, offset, second.remaining());
        }
        return result;
    }

    /** True when the access unit already carries an SPS (NAL type 7). */
    private static boolean hasSps(byte[] data) {
        final int limit = Math.min(data.length - 4, 8);
        for (int index = 0; index <= limit; ++index) {
            if (data[index] != 0 || data[index + 1] != 0) continue;
            if (data[index + 2] == 1) return (data[index + 3] & 0x1f) == 7;
            if (data[index + 2] == 0 && data[index + 3] == 1 && index + 4 < data.length) {
                return (data[index + 4] & 0x1f) == 7;
            }
        }
        return false;
    }
}
