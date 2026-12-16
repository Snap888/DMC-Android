package org.dmcrecomp.port;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

/**
 * Generates mobile-tuned UE3 configuration overrides (DevilEngine.ini & DevilInput.ini)
 * strictly inside app-private writable storage (internalDataDir/UserData/Config/).
 * Never modifies original files inside DevilGame/Config/ or Engine/Config/.
 */
public final class ConfigGenerator {

    public static final int PRESET_PERFORMANCE_720P       = 0;
    public static final int PRESET_BALANCED_900P          = 1;
    public static final int PRESET_HIGH_1080P             = 2;
    public static final int PRESET_ULTRA_PERFORMANCE_540P = 3;

    private ConfigGenerator() {}

    public static int[] computeRenderSize(int preset, int panelW, int panelH) {
        int sw = Math.max(panelW, panelH);
        int sh = Math.max(1, Math.min(panelW, panelH));
        if (sw < 320 || sh < 240) {
            sw = 1280;
            sh = 720;
        }

        int targetH;
        switch (preset) {
            case PRESET_ULTRA_PERFORMANCE_540P:
                targetH = 540;
                break;
            case PRESET_HIGH_1080P:
                targetH = 1080;
                break;
            case PRESET_BALANCED_900P:
                targetH = 900;
                break;
            case PRESET_PERFORMANCE_720P:
            default:
                targetH = 720;
                break;
        }

        if (targetH > sh)  targetH = sh;
        if (targetH < 360) targetH = sh;

        int targetW;
        if (targetH == sh) {
            targetW = sw;
        } else {
            double aspect = (double) sw / (double) sh;
            if (aspect < 1.33) aspect = 16.0 / 9.0;
            targetW = ((int) Math.round((double) targetH * aspect)) & ~1;
            if (targetW < targetH) targetW = targetH;
            if (targetW > sw)      targetW = sw;
        }
        return new int[] { targetW, targetH };
    }

    public static File writeMobileConfigs(
            File internalFilesDir,
            int preset,
            int fpsCap,
            int surfaceW,
            int surfaceH) throws IOException {
        return writeMobileConfigs(internalFilesDir, preset, fpsCap, surfaceW, surfaceH, false);
    }

    public static File writeMobileConfigs(
            File internalFilesDir,
            int preset,
            int fpsCap,
            int surfaceW,
            int surfaceH,
            boolean performanceBoost) throws IOException {

        File userDataDir = new File(internalFilesDir, "UserData");
        File configDir   = new File(userDataDir, "Config");
        File saveDir     = new File(userDataDir, "SaveData");
        File logsDir     = new File(userDataDir, "Logs");
        File dxvkCache   = new File(internalFilesDir, "dxvk_cache");

        ensureDir(userDataDir);
        ensureDir(configDir);
        ensureDir(saveDir);
        ensureDir(logsDir);
        ensureDir(dxvkCache);

        final boolean isUltra = (preset == PRESET_ULTRA_PERFORMANCE_540P);
        final boolean lowFx   = isUltra || performanceBoost;

        int maxLodWorld;
        int maxLodChar;
        int lodBiasWorld;
        int lodBiasChar;
        int lodBiasEffects;
        int poolSize;
        int maxAnisotropy;
        int maxShadowRes;
        int maxDomShadowRes;
        int apexMaxChunks;
        boolean highResShadows;
        boolean highResTextures;
        boolean enableApexCloth;

        switch (preset) {
            case PRESET_HIGH_1080P:
                maxLodWorld     = 2048;
                maxLodChar      = 2048;
                lodBiasWorld    = 0;
                lodBiasChar     = 0;
                lodBiasEffects  = lowFx ? 1 : 0;
                poolSize        = 512;
                maxAnisotropy   = lowFx ? 4 : 8;
                maxShadowRes    = lowFx ? 256 : 1024;
                maxDomShadowRes = lowFx ? 256 : 1344;
                apexMaxChunks   = lowFx ? 256 : 2147483647;
                highResShadows  = !lowFx;
                highResTextures = true;
                enableApexCloth = !lowFx;
                break;
            case PRESET_BALANCED_900P:
                maxLodWorld     = 2048;
                maxLodChar      = 2048;
                lodBiasWorld    = 0;
                lodBiasChar     = 0;
                lodBiasEffects  = lowFx ? 1 : 0;
                poolSize        = 384;
                maxAnisotropy   = lowFx ? 2 : 4;
                maxShadowRes    = lowFx ? 256 : 512;
                maxDomShadowRes = lowFx ? 256 : 1024;
                apexMaxChunks   = lowFx ? 256 : 2147483647;
                highResShadows  = false;
                highResTextures = true;
                enableApexCloth = !lowFx;
                break;
            case PRESET_ULTRA_PERFORMANCE_540P:
                maxLodWorld     = 512;
                maxLodChar      = 1024;
                lodBiasWorld    = 2;
                lodBiasChar     = 1;
                lodBiasEffects  = 1;
                poolSize        = 192;
                maxAnisotropy   = 2;
                maxShadowRes    = 256;
                maxDomShadowRes = 256;
                apexMaxChunks   = 128;
                highResShadows  = false;
                highResTextures = false;
                enableApexCloth = false;
                break;
            case PRESET_PERFORMANCE_720P:
            default:
                maxLodWorld     = 1024;
                maxLodChar      = 1024;
                lodBiasWorld    = 1;
                lodBiasChar     = 0;
                lodBiasEffects  = 1;
                poolSize        = 256;
                maxAnisotropy   = lowFx ? 2 : 4;
                maxShadowRes    = lowFx ? 256 : 512;
                maxDomShadowRes = lowFx ? 256 : 512;
                apexMaxChunks   = lowFx ? 128 : 512;
                highResShadows  = false;
                highResTextures = false;
                enableApexCloth = false;
                break;
        }

        final boolean enableShadows     = !lowFx;
        final boolean enableHeavyPostFx = !lowFx;
        final int detailMode            = lowFx ? 1 : 2;
        final int skelMeshLodBias       = isUltra ? 1 : 0;
        final int particleLodBias       = lowFx ? 1 : 0;
        final String maxDrawDistScale   = isUltra ? "0.85" : "1";
        final String apexLodBudget      = enableApexCloth ? "1000000000000000000000.0" : "0.0";

        int[] renderSz = computeRenderSize(preset, surfaceW, surfaceH);
        int resX = renderSz[0];
        int resY = renderSz[1];

        boolean smoothFps = fpsCap > 0;
        int maxSmoothFps  = smoothFps ? fpsCap : 120;

        /* All [SystemSettings] keys below are verified against Engine/Config/BaseEngine.ini,
         * DevilGame/Config/DefaultEngine.ini, and DMC-DevilMayCry.exe FSystemSettingsData.
         * FloatingPointRenderTargets=True and DynamicLights=True are always preserved so
         * UE3 HDR/Scaleform rendering and character lighting never black-screen. */
        Map<String, String> sysOverrides = new LinkedHashMap<>();
        sysOverrides.put("ResX", String.valueOf(resX));
        sysOverrides.put("ResY", String.valueOf(resY));
        sysOverrides.put("Fullscreen", "False");
        sysOverrides.put("UseVsync", "False");
        sysOverrides.put("AllowD3D11", "False");
        sysOverrides.put("bAllowD3D9MSAA", "False");
        sysOverrides.put("MaxMultiSamples", "1");
        sysOverrides.put("bEnableHighQualityAA", "False");
        sysOverrides.put("bAllowTemporalAA", "False");
        sysOverrides.put("bAllowPostprocessMLAA", "False");
        sysOverrides.put("FloatingPointRenderTargets", "True");
        sysOverrides.put("OneFrameThreadLag", "True");
        sysOverrides.put("DynamicLights", "True");
        sysOverrides.put("DirectionalLightmaps", "True");
        sysOverrides.put("SHSecondaryLighting", "True");
        sysOverrides.put("StaticDecals", "True");
        sysOverrides.put("FogVolumes", "True");
        sysOverrides.put("bAllowSeparateTranslucency", "True");
        sysOverrides.put("bEnableHighResolutionShadows", boolStr(highResShadows));
        sysOverrides.put("bEnableHighResolutionTextures", boolStr(highResTextures));
        sysOverrides.put("DynamicShadows", boolStr(enableShadows));
        sysOverrides.put("LightEnvironmentShadows", boolStr(enableShadows));
        sysOverrides.put("bAllowWholeSceneDominantShadows", boolStr(enableShadows));
        sysOverrides.put("bEnableForegroundShadowsOnWorld", boolStr(enableShadows));
        sysOverrides.put("MaxShadowResolution", String.valueOf(maxShadowRes));
        sysOverrides.put("MaxWholeSceneDominantShadowResolution", String.valueOf(maxDomShadowRes));
        sysOverrides.put("Bloom", boolStr(enableHeavyPostFx));
        sysOverrides.put("DepthOfField", boolStr(enableHeavyPostFx));
        sysOverrides.put("MotionBlur", boolStr(enableHeavyPostFx));
        sysOverrides.put("MotionBlurPause", boolStr(enableHeavyPostFx));
        sysOverrides.put("MotionBlurSkinning", enableHeavyPostFx ? "2" : "0");
        sysOverrides.put("Distortion", boolStr(enableHeavyPostFx));
        sysOverrides.put("FilteredDistortion", boolStr(enableHeavyPostFx));
        sysOverrides.put("DropParticleDistortion", boolStr(!enableHeavyPostFx));
        sysOverrides.put("AmbientOcclusion", "False");
        sysOverrides.put("bAllowLightShafts", boolStr(enableHeavyPostFx));
        sysOverrides.put("LensFlares", boolStr(enableHeavyPostFx));
        sysOverrides.put("AllowRadialBlur", boolStr(enableHeavyPostFx));
        sysOverrides.put("AllowSubsurfaceScattering", boolStr(enableHeavyPostFx));
        sysOverrides.put("AllowImageReflections", boolStr(enableHeavyPostFx));
        sysOverrides.put("AllowImageReflectionShadowing", boolStr(enableHeavyPostFx));
        sysOverrides.put("DynamicDecals", boolStr(enableHeavyPostFx));
        sysOverrides.put("UnbatchedDecals", boolStr(enableHeavyPostFx));
        sysOverrides.put("DecalCullDistanceScale", enableHeavyPostFx ? "1.0" : "0.5");
        sysOverrides.put("MaxAnisotropy", String.valueOf(maxAnisotropy));
        sysOverrides.put("DetailMode", String.valueOf(detailMode));
        sysOverrides.put("SkeletalMeshLODBias", String.valueOf(skelMeshLodBias));
        sysOverrides.put("ParticleLODBias", String.valueOf(particleLodBias));
        sysOverrides.put("MaxDrawDistanceScale", maxDrawDistScale);
        sysOverrides.put("ApexLODResourceBudget", apexLodBudget);
        sysOverrides.put("ApexDestructionMaxChunkIslandCount", String.valueOf(apexMaxChunks));
        sysOverrides.put("ApexDestructionMaxShapeCount", String.valueOf(apexMaxChunks));
        sysOverrides.put("bEnableParallelAPEXClothingFetch", "False");
        sysOverrides.put("bApexClothingAllowWorkBetweenSubsteps", "False");
        sysOverrides.put("bApexClothingAllowHardwareCloth", "False");
        sysOverrides.put("TEXTUREGROUP_World", texGroup(maxLodWorld, lodBiasWorld, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_WorldNormalMap", texGroup(maxLodWorld, lodBiasWorld, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_WorldSpecular", texGroup(maxLodWorld, lodBiasWorld, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_Character", texGroup(maxLodChar, lodBiasChar, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_CharacterNormalMap", texGroup(maxLodChar, lodBiasChar, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_Weapon", texGroup(maxLodChar, lodBiasChar, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_WeaponNormalMap", texGroup(maxLodChar, lodBiasChar, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_Effects", texGroup(maxLodWorld, lodBiasEffects, "linear", null));
        sysOverrides.put("TEXTUREGROUP_Lightmap", texGroup(maxLodWorld, lodBiasWorld, "aniso", null));
        sysOverrides.put("TEXTUREGROUP_Shadowmap", texGroup(maxLodWorld, lodBiasWorld, "aniso", "NumStreamedMips=3"));

        Map<String, String> streamOverrides = new LinkedHashMap<>();
        streamOverrides.put("PoolSize", String.valueOf(poolSize));
        streamOverrides.put("MemoryMargin", "32");

        Map<String, String> engineOverrides = new LinkedHashMap<>();
        engineOverrides.put("bDisablePhysXHardwareSupport", "True");
        engineOverrides.put("bSmoothFrameRate", boolStr(smoothFps));
        engineOverrides.put("MinSmoothedFrameRate", "22");
        engineOverrides.put("MaxSmoothedFrameRate", String.valueOf(maxSmoothFps));
        engineOverrides.put("bEnableApexClothing", boolStr(enableApexCloth));

        StringBuilder engineIni = new StringBuilder(2048);
        engineIni.append("; Auto-generated by DmC Recomp Android Launcher (writable UserData override)\n");
        appendIniSection(engineIni, "[SystemSettings]", sysOverrides);
        engineIni.append('\n');
        appendIniSection(engineIni, "[TextureStreaming]", streamOverrides);
        engineIni.append('\n');
        appendIniSection(engineIni, "[Engine.TextureStreaming]", streamOverrides);
        engineIni.append('\n');
        appendIniSection(engineIni, "[Engine.Engine]", engineOverrides);

        File engineIniFile = new File(configDir, "DevilEngine.ini");
        writeUtf8(engineIniFile, engineIni.toString());

        /* Also sync mobile-tuned keys into UE3's active My Games DevilEngine.ini
         * when it already exists (preserving all other 89 KB of UE3 settings). */
        File activeEngineIni = new File(userDataDir,
                "My Games/UnrealEngine3/DevilGame/Config/DevilEngine.ini");
        if (activeEngineIni.isFile() && activeEngineIni.length() > 1024L) {
            Map<String, Map<String, String>> sectionMap = new LinkedHashMap<>();
            sectionMap.put("[SystemSettings]", sysOverrides);
            sectionMap.put("[TextureStreaming]", streamOverrides);
            sectionMap.put("[Engine.TextureStreaming]", streamOverrides);
            sectionMap.put("[Engine.Engine]", engineOverrides);
            patchExistingIni(activeEngineIni, sectionMap);
        }

        /* DmC's QLOC PC wrapper reads My Games/UnrealEngine3/DevilGame/QlocConfig.ini
         * [Rendering] ResWidth/ResHeight/Fullscreen/VSync with higher priority than
         * DevilEngine.ini and -resx/-resy. Always sync it to the active preset. */
        File qlocDir = new File(userDataDir, "My Games/UnrealEngine3/DevilGame");
        ensureDir(qlocDir);
        File qlocIni = new File(qlocDir, "QlocConfig.ini");
        syncQlocConfigIni(qlocIni, resX, resY);

        String inputIni =
                "; Auto-generated by DmC Recomp Android Launcher (XInput-first mobile defaults)\n"
                + "[Engine.PlayerInput]\n"
                + "bEnableMouseSmoothing=False\n"
                + "[WinDrv.WindowsClient]\n"
                + "AllowJoystickInput=1\n";

        File inputIniFile = new File(configDir, "DevilInput.ini");
        writeUtf8(inputIniFile, inputIni);

        return engineIniFile;
    }

    private static String boolStr(boolean v) {
        return v ? "True" : "False";
    }

    private static String texGroup(int maxLod, int lodBias, String minMagFilter, String extra) {
        StringBuilder sb = new StringBuilder(96);
        sb.append("(MinLODSize=1,MaxLODSize=").append(maxLod)
          .append(",LODBias=").append(lodBias)
          .append(",MinMagFilter=").append(minMagFilter)
          .append(",MipFilter=point");
        if (extra != null && !extra.isEmpty()) {
            sb.append(',').append(extra);
        }
        sb.append(')');
        return sb.toString();
    }

    private static void appendIniSection(StringBuilder sb, String header, Map<String, String> entries) {
        sb.append(header).append('\n');
        for (Map.Entry<String, String> e : entries.entrySet()) {
            sb.append(e.getKey()).append('=').append(e.getValue()).append('\n');
        }
    }

    private static void appendMissingKeys(
            List<String> outLines,
            Map<String, String> activeMap,
            Map<String, String> activeOrig,
            Set<String> activeSeen) {
        if (activeMap == null) return;
        int insertAt = outLines.size();
        while (insertAt > 0 && outLines.get(insertAt - 1).trim().isEmpty()) {
            insertAt--;
        }
        for (Map.Entry<String, String> e : activeMap.entrySet()) {
            String keyLc = e.getKey();
            if (!activeSeen.contains(keyLc)) {
                String canonKey = activeOrig != null ? activeOrig.get(keyLc) : keyLc;
                outLines.add(insertAt++, (canonKey != null ? canonKey : keyLc) + "=" + e.getValue());
            }
        }
    }

    private static void patchExistingIni(File file, Map<String, Map<String, String>> sectionOverrides) {
        try {
            byte[] raw = new byte[(int) file.length()];
            try (FileInputStream fis = new FileInputStream(file)) {
                int off = 0;
                while (off < raw.length) {
                    int r = fis.read(raw, off, raw.length - off);
                    if (r <= 0) break;
                    off += r;
                }
            }
            Map<String, Map<String, String>> lowerSecMap = new LinkedHashMap<>();
            Map<String, Map<String, String>> origKeyMap  = new LinkedHashMap<>();
            for (Map.Entry<String, Map<String, String>> se : sectionOverrides.entrySet()) {
                String secLc = se.getKey().toLowerCase(java.util.Locale.US);
                Map<String, String> km = new LinkedHashMap<>();
                Map<String, String> okm = new LinkedHashMap<>();
                for (Map.Entry<String, String> ke : se.getValue().entrySet()) {
                    String kLc = ke.getKey().toLowerCase(java.util.Locale.US);
                    km.put(kLc, ke.getValue());
                    okm.put(kLc, ke.getKey());
                }
                lowerSecMap.put(secLc, km);
                origKeyMap.put(secLc, okm);
            }

            String text = new String(raw, StandardCharsets.UTF_8);
            String lineSep = text.contains("\r\n") ? "\r\n" : "\n";
            String[] lines = text.split("\\r?\\n", -1);
            List<String> outLines = new ArrayList<>(lines.length + 32);
            Map<String, String> activeMap = null;
            Map<String, String> activeOrig = null;
            Set<String> activeSeen = new HashSet<>();
            for (int i = 0; i < lines.length; i++) {
                String line = lines[i];
                String trimmed = line.trim();
                if (i == 0 && trimmed.startsWith("\uFEFF")) {
                    trimmed = trimmed.substring(1).trim();
                }
                if (trimmed.startsWith("[") && trimmed.endsWith("]")) {
                    appendMissingKeys(outLines, activeMap, activeOrig, activeSeen);
                    String secLc = trimmed.toLowerCase(java.util.Locale.US);
                    activeMap  = lowerSecMap.get(secLc);
                    activeOrig = origKeyMap.get(secLc);
                    activeSeen.clear();
                    outLines.add(line);
                } else if (activeMap != null
                        && !trimmed.startsWith(";")
                        && !trimmed.startsWith("#")) {
                    int eq = trimmed.indexOf('=');
                    if (eq > 0) {
                        String key = trimmed.substring(0, eq).trim();
                        String keyLc = key.toLowerCase(java.util.Locale.US);
                        String val = activeMap.get(keyLc);
                        if (val != null) {
                            String canonKey = activeOrig != null ? activeOrig.get(keyLc) : key;
                            outLines.add((canonKey != null ? canonKey : key) + "=" + val);
                            activeSeen.add(keyLc);
                        } else {
                            outLines.add(line);
                        }
                    } else {
                        outLines.add(line);
                    }
                } else {
                    outLines.add(line);
                }
            }
            appendMissingKeys(outLines, activeMap, activeOrig, activeSeen);

            StringBuilder out = new StringBuilder(text.length() + 1024);
            for (int i = 0; i < outLines.size(); i++) {
                out.append(outLines.get(i));
                if (i + 1 < outLines.size()) {
                    out.append(lineSep);
                }
            }
            writeUtf8(file, out.toString());
        } catch (IOException ignored) {
            /* Non-fatal: command-line -resx/-resy & D3D9 clamp still apply */
        }
    }

    private static void syncQlocConfigIni(File qlocFile, int resX, int resY) throws IOException {
        if (qlocFile.isFile() && qlocFile.length() > 0L) {
            byte[] raw = new byte[(int) qlocFile.length()];
            try (FileInputStream fis = new FileInputStream(qlocFile)) {
                int off = 0;
                while (off < raw.length) {
                    int r = fis.read(raw, off, raw.length - off);
                    if (r <= 0) break;
                    off += r;
                }
            }
            String text = new String(raw, StandardCharsets.UTF_8);
            String lower = text.toLowerCase(java.util.Locale.US);
            if (lower.contains("[rendering]") && lower.contains("reswidth") && lower.contains("resheight")) {
                Map<String, String> renOverrides = new LinkedHashMap<>();
                renOverrides.put("ResWidth", String.valueOf(resX));
                renOverrides.put("ResHeight", String.valueOf(resY));
                renOverrides.put("Fullscreen", "false");
                renOverrides.put("VSync", "false");
                Map<String, Map<String, String>> sectionMap = new LinkedHashMap<>();
                sectionMap.put("[Rendering]", renOverrides);
                patchExistingIni(qlocFile, sectionMap);
                return;
            }
        }
        String qlocContent =
                "[Game]\r\n"
                + "BuildVersion=100\r\n"
                + "\r\n"
                + "[Rendering]\r\n"
                + "ResWidth=" + resX + "\r\n"
                + "ResHeight=" + resY + "\r\n"
                + "Fullscreen=false\r\n"
                + "VSync=false\r\n";
        writeUtf8(qlocFile, qlocContent);
    }

    private static void ensureDir(File dir) throws IOException {
        if (!dir.exists() && !dir.mkdirs()) {
            throw new IOException("Failed creating directory: " + dir.getAbsolutePath());
        }
    }

    private static void writeUtf8(File file, String content) throws IOException {
        try (FileOutputStream fos = new FileOutputStream(file)) {
            fos.write(content.getBytes(StandardCharsets.UTF_8));
        }
    }
}
