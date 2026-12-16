package dev.nxnative.android;

import android.app.ActivityManager;
import android.content.Context;
import android.os.Build;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Per-SoC and per-game automatic optimization preset engine for Valhall Native.
 * Detects Mali/Immortalis SoCs + RAM tier and injects validated environment defaults
 * without ever overriding explicit user choices or env.txt overrides.
 */
public final class SocAutoTune {
    private SocAutoTune() {}

    static final String BOTW_TITLE_ID = "01007EF00011E000";
    static final String TOTK_TITLE_ID = "0100F2C0115B6000";
    static final String SMO_TITLE_ID = "0100000000010000";
    private static final String BUNDLED_MALISX2_ASSET = "drivers/malisx2-0.7.0-valhall-fix.zip";
    private static final String BUNDLED_MALISX2_DIR = "MaliSX2_0.7.1";
    private static final String BUNDLED_MALISX2_VERSION_TAG = "0.7.1";

    private static final Set<String> HEAVY_OOM_TITLES = new HashSet<>(Arrays.asList(
            BOTW_TITLE_ID,
            TOTK_TITLE_ID,
            "01007300020FA000", // Bayonetta
            "01007820196A6000", // Bayonetta 2
            "01004A4010FEA000", // Bayonetta 3
            "0100E95004038000", // Xenoblade Chronicles 2
            "010074F013262000", // Xenoblade Chronicles 3
            "0100FF500E34A000"  // Xenoblade Chronicles DE
    ));

    enum Tier {
        MALI_HIGH("Mali High", "Mali Gama Alta"),
        MALI_MID("Mali Mid", "Mali Gama Media"),
        MALI_ENTRY("Mali Entry", "Mali Gama Entrada"),
        NON_MALI("Non-Mali", "GPU no Mali");

        final String en, es;
        Tier(String en, String es) { this.en = en; this.es = es; }
        String label() { return I18n.t(en, es); }
    }

    static final class ChipInfo {
        final String socRaw, gpuName;
        final Tier tier;
        final int ramMb, availMb;
        final boolean armGpu;

        ChipInfo(String socRaw, String gpuName, Tier tier, int ramMb, int availMb, boolean armGpu) {
            this.socRaw = socRaw;
            this.gpuName = gpuName;
            this.tier = tier;
            this.ramMb = ramMb;
            this.availMb = availMb;
            this.armGpu = armGpu;
        }

        String displayChip() {
            String soc = friendlySoc(socRaw);
            String gpu = gpuName.isEmpty() ? "ARM Mali" : gpuName;
            if (!soc.isEmpty()) return soc + " · " + gpu;
            return gpu;
        }
    }

    static final class Preset {
        final ChipInfo chip;
        final String summary;
        final List<String> envLines;

        Preset(ChipInfo chip, String summary, List<String> envLines) {
            this.chip = chip;
            this.summary = summary;
            this.envLines = envLines;
        }
    }

    private static String prop(String k) {
        try {
            Class<?> sp = Class.forName("android.os.SystemProperties");
            Method get = sp.getMethod("get", String.class, String.class);
            String v = (String) get.invoke(null, k, "");
            return v == null ? "" : v.trim();
        } catch (Throwable t) {
            return "";
        }
    }

    private static String detectSocRaw() {
        String[] keys = {"ro.soc.model", "ro.mediatek.platform", "ro.hardware.chipname", "ro.board.platform", "ro.hardware"};
        for (String k : keys) {
            String v = prop(k);
            if (!v.isEmpty() && !"unknown".equalsIgnoreCase(v)) return v;
        }
        return Build.HARDWARE != null ? Build.HARDWARE : "";
    }

    private static String friendlySoc(String raw) {
        if (raw == null) return "";
        String u = raw.trim().toUpperCase(Locale.ROOT);
        switch (u) {
            case "MT6991": return "Dimensity 9400";
            case "MT6989": return "Dimensity 9300";
            case "MT6985": return "Dimensity 9200";
            case "MT6983": return "Dimensity 9000";
            case "MT6899": return "Dimensity 8400";
            case "MT6897": return "Dimensity 8300";
            case "MT6896": return "Dimensity 8200";
            case "MT6895": return "Dimensity 8100/8000";
            case "MT6893": case "MT6891": return "Dimensity 1200/1100";
            case "MT6886": return "Dimensity 7200";
            case "MT6878": return "Dimensity 7300";
            case "MT6877": return "Dimensity 900/1080";
            case "MT6789": return "Helio G99";
            case "MT6785": return "Helio G90T/G95";
            case "MT6781": return "Helio G96";
            case "S5E8835": return "Exynos 1380";
            case "S5E8825": return "Exynos 1280";
            case "GS201": return "Tensor G2";
            case "ZUMA": return "Tensor G3";
            case "ZUMAPRO": return "Tensor G4";
            default:
                return raw.trim();
        }
    }

    static ChipInfo detect(Context c) {
        Map<String, String> facts = Prefs.facts(c, Recommend.SYSTEM);
        String gpuName = facts != null ? facts.getOrDefault("gpu.name", "").trim() : "";
        if (gpuName.isEmpty()) {
            String gl = GpuGl.name();
            if (gl != null) gpuName = gl.trim();
        }
        boolean armGpu = (facts != null && dev.peanuts.ui.MaliDriver.arm(facts))
                || gpuName.toUpperCase(Locale.ROOT).contains("MALI")
                || gpuName.toUpperCase(Locale.ROOT).contains("IMMORTALIS");
        String socRaw = detectSocRaw();
        int ramMb = totalRamMb(c);
        int availMb = availRamMb(c);
        Tier tier = armGpu ? classifyMali(socRaw.toUpperCase(Locale.ROOT), gpuName.toUpperCase(Locale.ROOT)) : Tier.NON_MALI;
        return new ChipInfo(socRaw, gpuName, tier, ramMb, availMb, armGpu);
    }

    private static Tier classifyMali(String socKey, String g) {
        if (socKey.equals("MT6991") || socKey.equals("MT6989") || socKey.equals("MT6985") || socKey.equals("MT6983")
                || socKey.equals("MT6899") || socKey.equals("MT6897") || socKey.equals("MT6896")
                || socKey.equals("ZUMA") || socKey.equals("ZUMAPRO")
                || g.contains("IMMORTALIS") || g.contains("G720") || g.contains("G715") || g.contains("G710") || g.contains("G615")) {
            return Tier.MALI_HIGH;
        }
        if (socKey.equals("MT6895") || socKey.equals("MT6893") || socKey.equals("MT6891") || socKey.equals("MT6886")
                || socKey.equals("MT6878") || socKey.equals("MT6877") || socKey.equals("S5E8835") || socKey.equals("S5E8825")
                || socKey.equals("GS201")
                || g.contains("G610") || g.contains("G68") || g.contains("G78") || g.contains("G77")) {
            return Tier.MALI_MID;
        }
        if (socKey.equals("MT6789") || socKey.equals("MT6785") || socKey.equals("MT6781") || socKey.equals("MT6833")
                || socKey.equals("MT6835") || g.contains("G57") || g.contains("G52")) {
            return Tier.MALI_ENTRY;
        }
        return Tier.MALI_MID;
    }

    private static int totalRamMb(Context c) {
        try {
            ActivityManager am = (ActivityManager) c.getSystemService(Context.ACTIVITY_SERVICE);
            if (am == null) return 0;
            ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
            am.getMemoryInfo(mi);
            return (int) (mi.totalMem / (1024L * 1024L));
        } catch (RuntimeException e) {
            return 0;
        }
    }

    private static int availRamMb(Context c) {
        try {
            ActivityManager am = (ActivityManager) c.getSystemService(Context.ACTIVITY_SERVICE);
            if (am == null) return 0;
            ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
            am.getMemoryInfo(mi);
            return (int) (mi.availMem / (1024L * 1024L));
        } catch (RuntimeException e) {
            return 0;
        }
    }

    /**
     * MaliSX2 v0.7.0 supports Mali Valhall / 5th-Gen CSF (v10/v11/v12: G310/G510/G610/G710, G615/G715, G620/G720).
     * Arch 13+ (G725/G925) and Arch 6 (G71/G72) are excluded so we never force an incompatible driver.
     */
    static boolean isMaliSx2CsfGpu(ChipInfo chip) {
        if (chip == null || !chip.armGpu) return false;
        String g = chip.gpuName.toUpperCase(Locale.ROOT);
        if (g.contains("G925") || g.contains("G725") || g.contains("G71 ") || g.endsWith("G71")
                || g.contains("G72 ") || g.endsWith("G72")) {
            return false;
        }
        if (g.contains("G720") || g.contains("G620") || g.contains("G715") || g.contains("G615")
                || g.contains("G710") || g.contains("G610") || g.contains("G510") || g.contains("G310")) {
            return true;
        }
        String k = chip.socRaw.toUpperCase(Locale.ROOT);
        return k.equals("MT6897") || k.equals("MT6899") || k.equals("MT6989") || k.equals("MT6896")
                || k.equals("MT6895") || k.equals("MT6985") || k.equals("MT6983")
                || k.equals("ZUMA") || k.equals("ZUMAPRO");
    }

    private static boolean shouldUseBundledMaliSx2(Context c, String titleId, ChipInfo chip) {
        if ((!BOTW_TITLE_ID.equals(titleId) && !TOTK_TITLE_ID.equals(titleId) && !SMO_TITLE_ID.equals(titleId)) || !isMaliSx2CsfGpu(chip)) return false;
        // Respect any explicit per-game or global driver selection (including explicit "System").
        return GpuDriver.choice(c, titleId) == null && GpuDriver.selected(c) == null;
    }

    static synchronized File ensureBundledMaliSx2(Context c) {
        File root = GpuDriver.root(c);
        File target = new File(root, BUNDLED_MALISX2_DIR);
        File meta = new File(target, "meta.json");
        File so = new File(target, "libvulkan_malisx2.so");
        if (meta.isFile() && so.isFile() && so.length() > 0) {
            try {
                String txt = new String(Files.readAllBytes(meta.toPath()), StandardCharsets.UTF_8);
                if (txt.contains(BUNDLED_MALISX2_VERSION_TAG)) return target;
            } catch (IOException | SecurityException ignored) {
            }
        }
        if (!root.isDirectory() && !root.mkdirs()) return null;
        File tmp = new File(root, ".tmp-" + BUNDLED_MALISX2_DIR);
        DriverZip.deleteTree(tmp);
        if (!tmp.mkdirs()) return null;
        try (InputStream raw = c.getAssets().open(BUNDLED_MALISX2_ASSET);
             ZipInputStream zin = new ZipInputStream(raw)) {
            byte[] buf = new byte[32768];
            ZipEntry e;
            while ((e = zin.getNextEntry()) != null) {
                if (e.isDirectory()) continue;
                String name = new File(e.getName().replace('\\', '/')).getName();
                if (name.isEmpty() || name.startsWith(".")) continue;
                File out = new File(tmp, name);
                try (FileOutputStream fout = new FileOutputStream(out)) {
                    int n;
                    while ((n = zin.read(buf)) > 0) fout.write(buf, 0, n);
                }
                out.setReadable(true, false);
                if (name.endsWith(".so")) out.setExecutable(true, false);
            }
            File tmpMeta = new File(tmp, "meta.json");
            File tmpSo = new File(tmp, "libvulkan_malisx2.so");
            if (!tmpMeta.isFile() || !tmpSo.isFile() || tmpSo.length() == 0) {
                DriverZip.deleteTree(tmp);
                return null;
            }
            tmp.setReadable(true, false);
            tmp.setExecutable(true, false);
            DriverZip.deleteTree(target);
            if (!tmp.renameTo(target)) {
                DriverZip.deleteTree(tmp);
                return null;
            }
            return target;
        } catch (IOException | SecurityException e) {
            DriverZip.deleteTree(tmp);
            return null;
        }
    }

    static Preset forGame(Context c, String titleId) {
        ChipInfo chip = detect(c);
        List<String> lines = new ArrayList<>();
        if (chip.tier == Tier.NON_MALI) {
            return new Preset(chip, I18n.t("No Mali-specific tweaks for this GPU", "Sin ajustes específicos de Mali para esta GPU"), lines);
        }

        String id = titleId == null ? "" : titleId.trim().toUpperCase(Locale.ROOT);
        lines.add("DM_VK_TEX_MEMO_WAYS=4");
        // ramlan.10: BOTW gets LOAD_DC=2 and no ADPF cap. These must be set here,
        // once: duplicate env keys later in the list are dropped, first wins
        // (ramlan.9's log proved LOAD_DC stayed 1 and ADPF stayed 60).
        lines.add(BOTW_TITLE_ID.equals(id) ? "DM_VK_MALI_LOAD_DC=1" : "DM_VK_MALI_LOAD_DC=1"); // ramlan.26: quad fullscreen lighting/post skip tile load (Arm loadOp DC)
        lines.add("DM_VK_THERMAL_BG_C=72");
        if (BOTW_TITLE_ID.equals(id)) {
            lines.add("DM_VK_COMPILER_BG_CORES=1");
            lines.add("DM_VK_ADPF_CAP_PCT=100"); // ramlan.34: no ADPF target scaling down (was 60)
        } else if (chip.tier == Tier.MALI_HIGH) {
            lines.add("DM_VK_COMPILER_BG_CORES=1");
            lines.add("DM_VK_ADPF_CAP_PCT=50");
        } else if (chip.tier == Tier.MALI_MID) {
            lines.add("DM_VK_COMPILER_BG_CORES=1");
            lines.add("DM_VK_ADPF_CAP_PCT=60");
        } else {
            lines.add("DM_VK_COMPILER_BG_CORES=2");
            lines.add("DM_VK_ADPF_CAP_PCT=70");
        }

        // Anti-OOM guard for 6-8 GB Mali devices on heavy titles or low free RAM
        boolean oomGuard = (chip.ramMb > 0 && chip.ramMb <= 6500)
                || (chip.ramMb > 0 && chip.ramMb <= 8500 && HEAVY_OOM_TITLES.contains(id))
                || (chip.availMb > 0 && chip.availMb < 2200);
        if (oomGuard) {
            lines.add("DM_MEM_FILEBACK=1");
            lines.add("DM_MEM_FILEBACK_KINDS=shader,texture");
        }

        String summary;
        String tierLabel = chip.tier.label();
        if (BOTW_TITLE_ID.equals(id)) {
            lines.add("DM_OPMODE=0");          // ramlan: handheld 720p on Mali-G615 MC2
            // ramlan.7: full resolution, no DM_RES_SCALE default. ramlan.5's 0.5x gave the
            // same fps with the same slow-motion/glitching, so the bottleneck is not
            // resolution; the user chose full res and engine optimisation instead. The
            // user's own Resolution scale choice still wins when they set one.
            lines.add("DM_VK_TEX_SOFT=1");     // ramlan: soft textures save RAM
            // ramlan.9: real fps stuck 14-15 at full res after MRT dead-slot DC, so
            // attack the next measured candidates together: submit chunks of 300
            // draws instead of Mali's 2000 so the GPU starts while the rest records
            // (CHUNK_PASS stays 0 on Mali), LOAD_DC=2 so quad lighting/post passes
            // skip the tile load too, ADPF cap lifted from 60 (thermal guard 72C
            // still applies), and PROF on so the log carries mrt_dc/gpu-busy pace
            // counters for the next decision.
            lines.add("DM_VK_CHUNK=400"); // ramlan.30: 800+WORKER3 made presents bursty, FG pacer burst-reject killed ZeroFG (14->15); 400 generated in ramlan.27
            // ramlan.18 root-cause set: frame 61-67ms = GPU 45-49ms + ~14ms CPU/GPU
            // non-overlap (one frame in flight, replay idle ~38ms) + FIFO 60Hz quantise.
            // CHUNK_PASS splits main MRT pass so GPU starts while rest records;
            // WORKER_FRAMES=2 lets next frame record overlap; PUSH_DELTA cuts encoder
            // descriptor writes (~4500 sets/frame); GPU_FLOOR_PERIOD unclamps ADPF
            // target from 33.3ms so clocks can rise. FS_RELAXED stays 0 (glitch suspect).
            lines.add("DM_VK_CHUNK_PASS=0"); // ramlan.31 BIG: upstream default on Mali TBDR is 0 (vka_exec.c chunk_check); forcing 500 split the MRT G-buffer pass every 500 draws, each split = store+load ALL attachments (~29.5MB at 720p) on the tiler. Arm best practice: append to existing pass, load/store only when needed. .27 glitch suspects were CLASSIC_RP/DLOOP/LOAD_DC2/AFBC3/QUAD (all reverted .28), not this. env.txt=500 reverts
            lines.add("DM_VK_WORKER_FRAMES=2"); // ramlan.35 REVERT .34: character+grass glitch on user test (16->32, no FPS gain); back to clean .32 sync depth
            lines.add("DM_VK_PRESENT_PREWAIT=1"); // ramlan.35 REVERT .34 glitch: present thread CPU-waits game fence again (clean .32 behaviour)
            lines.add("DM_VK_PRESENT_TL_NO_PREWAIT=0"); // ramlan.35 REVERT .34 glitch
            lines.add("DM_LSFG_GEN_PREWAIT=1"); // ramlan.35 REVERT .34 glitch: generated-frame copy carries fence again
            lines.add("DM_VK_PUSH_DELTA=1"); // ramlan.35: delta push already on Mali via env (code default is Turnip/Qualcomm only); verified in user .34 log
            lines.add("DM_VK_DESC_TMPL=1"); // ramlan.35 recording stack: 4-way drv/support memos + 8-entry layout memo (1-slot thrash on A-B-A materials forced fresh spans + delta re-push); env.txt=0 reverts
            lines.add("DM_VK_UB_PARTIAL=1"); // ramlan.35 recording stack: pending-snap shadow copy (first sighting copies once, not twice; 64-slot hash) + 256-slot LRU shadow memo in code; env.txt=0 reverts snap
            lines.add("DM_VK_GPU_FLOOR_PERIOD=8.3"); // ramlan.32: ADPF span target 8.3ms asks governor for top GPU clock (was 16.7); thermal guard still applies. env.txt=16.7 reverts if heat/throttle
            // ramlan.32: explicit-on pass/barrier/attachment levers (upstream defaults,
            // pinned so no profile/remote rule can silently turn them off; log proves):
            // PASS_KEEP/BAR_KEEP keep MRT pass open across SET_RT/game barriers,
            // RP_SCOPED_BAR scoped barriers, UB_DEFER cross-pass uniform defer,
            // MRT_DC dead-slot load+store DONT_CARE, MDI_GPU indirect count on GPU.
            lines.add("DM_VK_PASS_KEEP=1");
            lines.add("DM_VK_BAR_KEEP=1");
            lines.add("DM_VK_RP_SCOPED_BAR=1");
            lines.add("DM_VK_UB_DEFER_CROSS_PASS=1");
            lines.add("DM_VK_MRT_DC=1");
            lines.add("DM_VK_MDI_GPU=1");
            lines.add("DM_VK_PSO_SLOTS=1"); // ramlan.32: 1 bg compile at once, less CPU/thermal steal from frame path
            lines.add("DM_VK_PROF=0"); // ramlan.27: PROF=1 timed EVERY draw (~10 cntvct/draw); pace sampling (1/16) stays
            // ramlan.11: every GPU-lightening lever from the audit in one version, each with its
            // own env gate so a broken-looking one can be switched off alone in env.txt (user lines
            // win over these; applyEnv also drops any key an earlier line already set, so each key
            // below is written once here and nowhere earlier with a different value).
            lines.add("DM_VK_VRS=0"); // ramlan.35: VRS ext not on MaliSX2 0.7.1 device (user .34 log), dead code path off
            lines.add("DM_VK_FS_RELAXED=2");        // ramlan.31 BIG: fp16 fragment arithmetic + Inputs/samples (Maxwell original was fp16, translator dropped it); mode1 clean in ramlan.21, mode2 is the bigger cut. env.txt=1 or 0 reverts if banding/shimmer
            lines.add("DM_VK_POOL_FB=0");           // restore early-ZS on alpha-test grass; =1 back if pool textures go missing
            lines.add("DM_VK_INSTANCE=1");          // instanced vegetation runs; Game settings toggle writes the same key first when on
            lines.add("DM_VK_MALI_NO_AFBC=1"); // ramlan.28: AFBC3 glitch suspect, back to clean ramlan.24 // ramlan.26: AFBC on learned-safe, danger pairs off // ramlan.19: AFBC on learned-safe images, danger pairs still off      // AFBC on except danger pairs; =1 old behaviour if colours break
            lines.add("DM_VK_DISPATCH_DEFER=1");    // compute need not close the MRT pass; =0 old behaviour
            lines.add("DM_RES_SCALE_MODE=off");   // ramlan.17: selective 0.5x POT shadow/cube + <=640 bloom only; scene stays full res; =off disables
            lines.add("DM_VK_TEX_ANISO_MAX=0"); // ramlan.19     // ramlan.16: aniso cap 2 alone (ramlan.15 colours clean; GPU busy p50 44ms grass scene); =0 guest as-is
            lines.add("DM_VK_TEX_LOD_BIAS=0"); // ramlan.19: texture bandwidth, blur cost // ramlan.18: texture bandwidth    // +0.5 mip bias (float env); =0 off
            // VRS 2x2 VFX skipped in ramlan.11: no fragment-shading-rate extension/feature/pipeline
            // state in the host and no provable VFX-only draw marker (see implementation report)
            lines.add("DM_VK_CLASSIC_RP=0"); // ramlan.28: classic RP glitch suspect (ramlan.11/.19 pattern), dynamic clean ramlan.24 // ramlan.26: classic RP, tile merging path, DC ops in rpkey // ramlan.19: classic render passes, less CPU/pass        // classic render passes (MRT DC ops are in the rpkey since ramlan.8); =0 dynamic
            lines.add("DM_VK_FB_LOOP=1"); // ramlan.19: keep feedback passes in tile; decals may go stale          // no attachment feedback-loop extensions; =1 back if decals go stale
            lines.add("DM_VK_FRAME_RATE=0"); // ramlan.19: release 60Hz window vote, 120Hz panel        // release the ~60 Hz window frame-rate vote; =1 old behaviour
            lines.add("DM_VK_TEX_SOFT_LEVELS=1"); // ramlan.19: drop 2 finest mips, close blur   // soft textures drop 2 finest mips; =1 back if close textures blur
            // ramlan.19 aggressive 30fps package (user order, no half measures):
            // mailbox present kills FIFO slot quantisation; grass pixel shaders skipped
            // (uking_grass 1.6.0 variants, visual cost: grass thins/vanishes);
            // depth-feedback pass splits off; DS state not re-set per pass.
            lines.add("DM_VK_PRESENT_MAILBOX=1");
            lines.add("DM_VK_DEPTH_FEEDBACK_SPLIT=0");
            lines.add("DM_VK_DS_PASS=0");
            // ramlan.22: upstream 2.1.0 base, ZeroFG untouched, no culling, full image.
            // Non-visual engine package only: overlap, mailbox, MRT DC (code), instance,
            // dispatch defer, encoder batching. Grass/shadow/visual cuts cancelled by user.
            lines.add("DM_VK_ENC_BATCH=4096"); // ramlan.25: upstream default, 16384 suspect in recording regression
            // ramlan.23: ZeroFG ReallyZero (official 2.1.0's clean Mali FG), no culling,
            // full image; env.txt DM_FG_ENGINE=lsfg returns to the old backend
            lines.add("DM_FG_ENGINE=zerofg");
            lines.add("DM_FG_MODE=0");
            lines.add("DM_ZEROFG_MODE=0");
            lines.add("DM_ZEROFG_BACKEND=0");
            lines.add("DM_ZEROFG_RGBA8_OUT=1");
            lines.add("DM_ZEROFG_FORCE=1"); // ramlan.30: ZeroFG generates every frame with a previous frame, pacer burst/warm cannot veto (env.txt=0 restores pacer)
            lines.add("DM_LSFG_MIN_FPS=0"); // ramlan.30: no min-base floor at real 14
            lines.add("DM_VK_GPUPROF=600"); // ramlan.30: 1 frame/600 GPU pass breakdown in log (gpu prof: by site) for next lever; encoder off that frame only
            lines.add("DM_VK_ENC_TAIL=16384"); // ramlan.25: upstream default
            // ramlan.27 target real 30, engine only, graphics untouched:
            // DLOOP_KEEP: depth sample+write draws keep the MRT pass open instead of
            // dread-splitting it (driver has no attachment-feedback-loop ext; each
            // split = store+load all attachments on the tiler, PPSSPP Mali evidence:
            // passes/copies are the first cost). env.txt DM_VK_DLOOP_KEEP=0 reverts.
            lines.add("DM_VK_DLOOP_KEEP=0"); // ramlan.28: depth-feedback pass-keep = prime terrain-stretch suspect, off
            // QUAD_SHFL: pixel warp shuffles inside a quad become quad swaps
            // (default on Turnip only; Mali warp is 16 lanes, one-lane subgroups
            // otherwise). env.txt DM_VK_QUAD_SHFL=0 reverts if colours break.
            lines.add("DM_VK_QUAD_SHFL=0"); // ramlan.28: quad shuffle untested on Mali, glitch suspect, off
            // ramlan.29 recording attack (30.1 ms/frame at 4446 draws, thermal 2):
            // pin replay/recording thread to big cores (Dimensity 7300: cpus 4-7 are
            // the 2.5 GHz A78 cluster, compiler bg already pinned to 0-3); env.txt
            // DM_VK_AFF_REPLAY=0 reverts if recording gets worse (core order differs).
            lines.add("DM_VK_AFF_REPLAY=240");
            // ASTC decode UNORM8 (Arm: 32bpp post-decode, texture cache): explicit on;
            // note MaliSX2 0.7.1 stock lacks VK_EXT_astc_decode_mode (log UNORM8=0,
            // driver_id 9 = ARM proprietary so default already 1) so this is a no-op
            // until a driver exposes the ext again, as 0.7.0 Valhall Fix did.
            lines.add("DM_VK_ASTC_UNORM8=1");
            if (!Prefs.chosenFpsCap(c, id)) lines.add("DM_FPS_LIMIT=30");
            if (shouldUseBundledMaliSx2(c, id, chip)) {
                summary = "BOTW (" + tierLabel + "): 30 fps · " + I18n.t(
                        "MaliSX2 0.7.1 driver (credits ARMSX2/bmdhacks) + TBDR Load-DC + Anti-OOM",
                        "Driver MaliSX2 0.7.1 (créditos ARMSX2/bmdhacks) + TBDR Load-DC + Anti-OOM");
            } else {
                summary = "BOTW (" + tierLabel + "): 30 fps · " + I18n.t("TBDR Load-DC + 4-way Memo + Thermal/OOM Guard", "TBDR Load-DC + Memo 4 vías + Protección Térmica/RAM");
            }
        } else if (TOTK_TITLE_ID.equals(id)) {
            if (!Prefs.chosenFpsCap(c, id)) lines.add("DM_FPS_LIMIT=30");
            if (shouldUseBundledMaliSx2(c, id, chip)) {
                summary = "TOTK (" + tierLabel + "): 30 fps · " + I18n.t(
                        "MaliSX2 0.7.1 driver (credits ARMSX2/bmdhacks) + TBDR + Anti-OOM",
                        "Driver MaliSX2 0.7.1 (créditos ARMSX2/bmdhacks) + TBDR + Anti-OOM");
            } else {
                summary = "TOTK (" + tierLabel + "): 30 fps · " + I18n.t("TBDR Load-DC + 4-way Memo + Anti-OOM", "TBDR Load-DC + Memo 4 vías + Anti-OOM");
            }
        } else if ("0100F9F00C696000".equals(id)) {
            lines.add("PN_AUDIO_FOLLOW=0");
            if (!Prefs.chosenFpsCap(c, id)) lines.add("DM_FPS_LIMIT=30");
            summary = "CTR Nitro-Fueled (" + tierLabel + "): 30 fps · " + I18n.t("Audio Clock Fix (PN_AUDIO_FOLLOW=0)", "Audio estable (PN_AUDIO_FOLLOW=0)");
        } else if ("01007300020FA000".equals(id) || "01007820196A6000".equals(id) || "01004A4010FEA000".equals(id)) {
            lines.add("DM_VK_ASTC_UNORM8=1");
            summary = "Bayonetta (" + tierLabel + "): " + I18n.t("ASTC UNORM8 + TBDR + Anti-OOM", "ASTC UNORM8 + TBDR + Anti-OOM");
        } else if (SMO_TITLE_ID.equals(id)) {
            if (shouldUseBundledMaliSx2(c, id, chip)) {
                summary = "Super Mario Odyssey (" + tierLabel + "): " + I18n.t(
                        "MaliSX2 0.7.1 driver (credits ARMSX2/bmdhacks) + 4-way Memo + TBDR Load-DC + Thermal Guard",
                        "Driver MaliSX2 0.7.1 (créditos ARMSX2/bmdhacks) + Memo 4 vías + TBDR Load-DC + Control Térmico");
            } else {
                summary = "Super Mario Odyssey (" + tierLabel + "): " + I18n.t("4-way Memo + TBDR Load-DC + Thermal Guard", "Memo 4 vías + TBDR Load-DC + Control Térmico");
            }
        } else if ("0100152000022000".equals(id)) {
            summary = "Mario Kart 8 Deluxe (" + tierLabel + "): " + I18n.t("4-way Memo + TBDR Load-DC + Thermal Guard", "Memo 4 vías + TBDR Load-DC + Control Térmico");
        } else {
            summary = I18n.t("Auto profile", "Perfil automático") + " (" + tierLabel + "): " + I18n.t(
                    "TBDR Load-DC + 4-way Memo + Thermal Guard" + (oomGuard ? " + Anti-OOM" : ""),
                    "TBDR Load-DC + Memo 4 vías + Control Térmico" + (oomGuard ? " + Anti-OOM" : ""));
        }
        return new Preset(chip, summary, Collections.unmodifiableList(lines));
    }

    private static boolean hasKey(List<String> env, String key) {
        String prefix = key + "=";
        for (String kv : env) {
            if (kv.startsWith(prefix)) return true;
        }
        return false;
    }

    static String applyEnv(Context c, String titleId, List<String> env) {
        if (!Prefs.autoTune(c)) return "[nxlaunch] auto-tune: off (disabled in Settings)";
        Preset p = forGame(c, titleId);
        if (p.envLines.isEmpty()) {
            return "[nxlaunch] auto-tune: skipped (" + p.chip.displayChip() + ", " + p.chip.tier.en + ")";
        }
        List<String> added = new ArrayList<>();
        String id = titleId == null ? "" : titleId.trim().toUpperCase(Locale.ROOT);
        if (shouldUseBundledMaliSx2(c, id, p.chip) && !hasKey(env, "DM_VK_DRIVER")) {
            File drvDir = ensureBundledMaliSx2(c);
            if (drvDir != null) {
                String kv = "DM_VK_DRIVER=" + drvDir.getPath();
                env.add(kv);
                added.add(kv);
            }
        }
        // Priority: User env/GUI > Remote mali_profiles.json > Built-in SocAutoTune
        for (String kv : MaliProfiles.envFor(c, id, p.chip)) {
            int eq = kv.indexOf('=');
            if (eq <= 0) continue;
            String k = kv.substring(0, eq).trim();
            if (!hasKey(env, k)) {
                env.add(kv);
                added.add(kv + " [remote]");
            }
        }
        for (String kv : p.envLines) {
            int eq = kv.indexOf('=');
            if (eq <= 0) continue;
            String k = kv.substring(0, eq);
            if (!hasKey(env, k)) {
                env.add(kv);
                added.add(kv);
            }
        }
        return "[nxlaunch] auto-tune: " + p.chip.displayChip() + " [" + p.chip.tier.en + ", RAM " + p.chip.availMb + "/" + p.chip.ramMb + " MB] · "
                + p.summary + " · applied=[" + String.join(", ", added) + "]";
    }

    static String activeBundledDriverLabel(Context c, String titleId) {
        if (!Prefs.autoTune(c)) return null;
        String id = titleId == null ? "" : titleId.trim().toUpperCase(Locale.ROOT);
        return shouldUseBundledMaliSx2(c, id, detect(c)) ? "MaliSX2 0.7.1" : null;
    }

    static String toastText(Context c, String titleId) {
        if (!Prefs.autoTune(c)) return null;
        Preset p = forGame(c, titleId);
        if (p.envLines.isEmpty()) return null;
        return I18n.t("Optimal profile applied (", "Perfil óptimo aplicado (") + p.chip.displayChip() + "): " + p.summary;
    }

    static String cardTitle() {
        return I18n.t("Detected Auto-Profile", "Perfil automático detectado");
    }

    static String cardBody(Context c, String titleId) {
        if (!Prefs.autoTune(c)) return null;
        Preset p = forGame(c, titleId);
        if (p.envLines.isEmpty()) return null;
        return "Chip: " + p.chip.displayChip() + " (" + p.chip.tier.label() + ")\n"
                + p.summary + "\n"
                + I18n.t("Your manual settings and env.txt always take priority.", "Tus ajustes manuales y env.txt siempre tienen prioridad.");
    }

    public static String gameSummary(Context c, String titleId) {
        if (!Prefs.autoTune(c)) return null;
        Preset p = forGame(c, titleId);
        if (p.envLines.isEmpty()) return null;
        return p.chip.displayChip() + "\n" + p.summary;
    }

    static String settingsSummary(Context c) {
        ChipInfo chip = detect(c);
        if (!Prefs.autoTune(c)) return I18n.t("Off · using manual settings (", "Desactivado · usa ajustes manuales (") + chip.displayChip() + ")";
        if (chip.tier == Tier.NON_MALI) return I18n.t("Standby · ", "En espera · ") + chip.displayChip();
        return I18n.t("Active · ", "Activo · ") + chip.displayChip() + " [" + chip.tier.label() + "]";
    }

    /** Short GPU badge for Home UI (null if not Mali or detection has not completed yet). */
    public static String chipBadge(Context c) {
        if (!Prefs.autoTune(c)) return null;
        ChipInfo chip = detect(c);
        if (chip.tier == Tier.NON_MALI) return null;
        String g = chip.gpuName;
        if (g.isEmpty()) return "Mali";
        return g.length() > 24 ? g.substring(0, 24) : g;
    }

    /** Detailed device capability text for Settings or Readiness summary. */
    public static String chipDetails(Context c) {
        ChipInfo chip = detect(c);
        String ram = chip.ramMb > 0 ? chip.availMb + " / " + chip.ramMb + " MB" : "?";
        return chip.displayChip() + " · " + chip.tier.label() + " · RAM " + ram;
    }
}
