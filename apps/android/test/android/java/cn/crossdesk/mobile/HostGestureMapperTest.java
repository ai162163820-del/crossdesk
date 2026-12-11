package cn.crossdesk.mobile;

import androidx.test.ext.junit.runners.AndroidJUnit4;
import org.junit.Test;
import org.junit.runner.RunWith;
import static org.junit.Assert.*;

/** Regression checks for the controller-to-gesture classification. */
@RunWith(AndroidJUnit4.class)
public class HostGestureMapperTest {
    private static final float EPSILON = .01f;

    @Test public void quickPressBecomesTap() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        mapper.down(.5f, .5f, 1000);
        HostGestureMapper.Gesture gesture = mapper.up(.5f, .5f, 1120);
        assertEquals(HostGestureMapper.KIND_TAP, gesture.kind);
        assertEquals(499.5f, gesture.xs[0], EPSILON);
    }

    @Test public void subSlopJitterStaysTap() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        mapper.setTouchSlopPx(16f);
        mapper.down(.5f, .5f, 0);
        assertEquals(HostGestureMapper.KIND_TAP, mapper.up(.5005f, .5005f, 120).kind);
    }

    @Test public void heldPressBecomesLongPress() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        mapper.down(.3f, .3f, 0);
        HostGestureMapper.Gesture gesture = mapper.up(.3f, .3f, 700);
        assertEquals(HostGestureMapper.KIND_LONG_PRESS, gesture.kind);
        assertEquals(HostGestureMapper.LONG_PRESS_DURATION_MS, gesture.durationMs);
    }

    @Test public void dragBecomesSingleSwipe() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        mapper.down(.5f, .8f, 0);
        mapper.move(.5f, .7f, 60);
        mapper.move(.5f, .6f, 120);
        HostGestureMapper.Gesture gesture = mapper.up(.5f, .5f, 200);
        assertEquals(HostGestureMapper.KIND_SWIPE, gesture.kind);
        assertTrue(gesture.points() >= 4);
        assertEquals(999.5f, gesture.ys[gesture.points() - 1], EPSILON);
    }

    @Test public void wheelScrollsBothDirections() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        HostGestureMapper.Gesture down = mapper.scroll(3, .5f, .5f);
        HostGestureMapper.Gesture up = mapper.scroll(-3, .5f, .5f);
        assertTrue(down.ys[1] < down.ys[0]);
        assertTrue(up.ys[1] > up.ys[0]);
    }

    @Test public void releaseWithoutPressIsIgnored() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        assertFalse(mapper.up(.5f, .5f, 100).valid());
    }

    @Test public void cancelDropsPendingPress() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1000, 2000);
        mapper.down(.5f, .5f, 0);
        mapper.cancel();
        assertFalse(mapper.up(.5f, .5f, 120).valid());
    }

    @Test public void viewportClampsToLastPixel() {
        HostGestureMapper mapper = new HostGestureMapper();
        mapper.setViewport(1080, 2400);
        mapper.down(1f, 1f, 0);
        HostGestureMapper.Gesture gesture = mapper.up(1f, 1f, 100);
        assertEquals(1079f, gesture.xs[0], EPSILON);
        assertEquals(2399f, gesture.ys[0], EPSILON);
    }
}
