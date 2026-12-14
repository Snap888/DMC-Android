package org.dmcrecomp.port;

import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;

/**
 * Translates Android physical Bluetooth/USB gamepads (Xbox, DualSense, Gamesir,
 * Backbone, Switch Pro) into Win32 XINPUT_STATE bitmasks and axes for xinput_hle.c.
 */
public class GamepadInputMapper {

    /* Standard Win32 XINPUT_GAMEPAD_* button masks */
    public static final int XINPUT_DPAD_UP        = 0x0001;
    public static final int XINPUT_DPAD_DOWN      = 0x0002;
    public static final int XINPUT_DPAD_LEFT      = 0x0004;
    public static final int XINPUT_DPAD_RIGHT     = 0x0008;
    public static final int XINPUT_START          = 0x0010;
    public static final int XINPUT_BACK           = 0x0020;
    public static final int XINPUT_LEFT_THUMB     = 0x0040;
    public static final int XINPUT_RIGHT_THUMB    = 0x0080;
    public static final int XINPUT_LEFT_SHOULDER  = 0x0100;
    public static final int XINPUT_RIGHT_SHOULDER = 0x0200;
    public static final int XINPUT_A              = 0x1000;
    public static final int XINPUT_B              = 0x2000;
    public static final int XINPUT_X              = 0x4000;
    public static final int XINPUT_Y              = 0x8000;

    private static final float STICK_DEADZONE = 0.12f;

    private int buttonsMask;
    private int leftTrigger;
    private int rightTrigger;
    private int thumbLX;
    private int thumbLY;
    private int thumbRX;
    private int thumbRY;
    private boolean physicalConnected;

    public interface OnPhysicalStateListener {
        void onPhysicalGamepadActiveChanged(boolean active);
    }

    private OnPhysicalStateListener listener;

    public void setListener(OnPhysicalStateListener listener) {
        this.listener = listener;
    }

    public boolean isPhysicalConnected() {
        return physicalConnected;
    }

    public static boolean isGamepadDevice(InputDevice dev) {
        if (dev == null || dev.isVirtual()) return false;
        int sources = dev.getSources();
        boolean hasPadSrc = ((sources & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD)
                         || ((sources & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK);
        if (!hasPadSrc) return false;
        /* Ignore built-in fingerprint/touch kernel nodes (e.g. POCO/Xiaomi uinput-fpc reports SOURCE_GAMEPAD) */
        String name = dev.getName();
        if (name != null) {
            String low = name.toLowerCase();
            if (low.contains("fpc") || low.contains("fingerprint") || low.contains("goodix")
                    || low.contains("silead") || low.contains("focaltech") || low.contains("touch")) {
                return false;
            }
        }
        /* Require actual gamepad face buttons (A/B) so only real controllers trigger physical mode */
        boolean[] keys = dev.hasKeys(KeyEvent.KEYCODE_BUTTON_A, KeyEvent.KEYCODE_BUTTON_B);
        return keys != null && keys.length >= 2 && (keys[0] || keys[1]);
    }

    public boolean detectConnectedGamepads() {
        boolean found = false;
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice dev = InputDevice.getDevice(id);
            if (isGamepadDevice(dev)) {
                found = true;
                break;
            }
        }
        setPhysicalActive(found);
        return found;
    }

    public boolean onKeyEvent(KeyEvent event) {
        if (!isGamepadDevice(event.getDevice())) {
            return false;
        }
        int bit = mapKeyCodeToXInput(event.getKeyCode());
        if (bit == 0) {
            if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_L2) {
                leftTrigger = (event.getAction() == KeyEvent.ACTION_DOWN) ? 255 : 0;
                setPhysicalActive(true);
                pushState();
                return true;
            }
            if (event.getKeyCode() == KeyEvent.KEYCODE_BUTTON_R2) {
                rightTrigger = (event.getAction() == KeyEvent.ACTION_DOWN) ? 255 : 0;
                setPhysicalActive(true);
                pushState();
                return true;
            }
            return false;
        }
        if (event.getAction() == KeyEvent.ACTION_DOWN) {
            buttonsMask |= bit;
        } else if (event.getAction() == KeyEvent.ACTION_UP) {
            buttonsMask &= ~bit;
        }
        setPhysicalActive(true);
        pushState();
        return true;
    }

    public boolean onGenericMotionEvent(MotionEvent event) {
        if (!isGamepadDevice(event.getDevice()) ||
            event.getAction() != MotionEvent.ACTION_MOVE) {
            return false;
        }
        setPhysicalActive(true);

        float lx = applyDeadzone(event.getAxisValue(MotionEvent.AXIS_X));
        float ly = applyDeadzone(-event.getAxisValue(MotionEvent.AXIS_Y)); /* XInput +Y is up */
        float rx = applyDeadzone(event.getAxisValue(MotionEvent.AXIS_Z));
        float ry = applyDeadzone(-event.getAxisValue(MotionEvent.AXIS_RZ));

        thumbLX = floatToStick(lx);
        thumbLY = floatToStick(ly);
        thumbRX = floatToStick(rx);
        thumbRY = floatToStick(ry);

        float lt = Math.max(event.getAxisValue(MotionEvent.AXIS_LTRIGGER),
                            event.getAxisValue(MotionEvent.AXIS_BRAKE));
        float rt = Math.max(event.getAxisValue(MotionEvent.AXIS_RTRIGGER),
                            event.getAxisValue(MotionEvent.AXIS_GAS));
        leftTrigger  = Math.max(0, Math.min(255, Math.round(lt * 255.0f)));
        rightTrigger = Math.max(0, Math.min(255, Math.round(rt * 255.0f)));

        float hatX = event.getAxisValue(MotionEvent.AXIS_HAT_X);
        float hatY = event.getAxisValue(MotionEvent.AXIS_HAT_Y);
        buttonsMask &= ~(XINPUT_DPAD_LEFT | XINPUT_DPAD_RIGHT | XINPUT_DPAD_UP | XINPUT_DPAD_DOWN);
        if (hatX < -0.5f) buttonsMask |= XINPUT_DPAD_LEFT;
        if (hatX >  0.5f) buttonsMask |= XINPUT_DPAD_RIGHT;
        if (hatY < -0.5f) buttonsMask |= XINPUT_DPAD_UP;
        if (hatY >  0.5f) buttonsMask |= XINPUT_DPAD_DOWN;

        pushState();
        return true;
    }

    private void setPhysicalActive(boolean active) {
        if (physicalConnected != active) {
            physicalConnected = active;
            if (listener != null) {
                listener.onPhysicalGamepadActiveChanged(active);
            }
        }
    }

    private void pushState() {
        NativeEngineBridge.nativeUpdateXInput(
                buttonsMask, leftTrigger, rightTrigger,
                thumbLX, thumbLY, thumbRX, thumbRY,
                true);
    }

    private static float applyDeadzone(float v) {
        if (Math.abs(v) < STICK_DEADZONE) return 0.0f;
        float sign = Math.signum(v);
        float norm = (Math.abs(v) - STICK_DEADZONE) / (1.0f - STICK_DEADZONE);
        return sign * Math.min(1.0f, norm);
    }

    private static int floatToStick(float v) {
        int val = Math.round(v * 32767.0f);
        if (val > 32767) return 32767;
        if (val < -32768) return -32768;
        return val;
    }

    private static int mapKeyCodeToXInput(int keyCode) {
        switch (keyCode) {
            case KeyEvent.KEYCODE_BUTTON_A:      return XINPUT_A;
            case KeyEvent.KEYCODE_BUTTON_B:      return XINPUT_B;
            case KeyEvent.KEYCODE_BUTTON_X:      return XINPUT_X;
            case KeyEvent.KEYCODE_BUTTON_Y:      return XINPUT_Y;
            case KeyEvent.KEYCODE_BUTTON_L1:     return XINPUT_LEFT_SHOULDER;
            case KeyEvent.KEYCODE_BUTTON_R1:     return XINPUT_RIGHT_SHOULDER;
            case KeyEvent.KEYCODE_BUTTON_THUMBL: return XINPUT_LEFT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_THUMBR: return XINPUT_RIGHT_THUMB;
            case KeyEvent.KEYCODE_BUTTON_START:  return XINPUT_START;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return XINPUT_BACK;
            case KeyEvent.KEYCODE_DPAD_UP:       return XINPUT_DPAD_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN:     return XINPUT_DPAD_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT:     return XINPUT_DPAD_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT:    return XINPUT_DPAD_RIGHT;
            default:                             return 0;
        }
    }
}
