package com.mess1on.socfreqcap

import android.util.Log
import java.io.ByteArrayOutputStream
import java.io.EOFException
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.charset.StandardCharsets
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledFuture
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger

/**
 * root 通道：优先复用持久化 `su` 会话（省去每次 `su -c` 的 fork/SELinux 开销），
 * 超时或流异常断开时销毁会话并兜底单次 `su -c <cmd>`。
 *
 * 三条约束（真机踩出来的）：
 * 1) stdout / stderr 必须各自起线程读，否则另一路写满 64KB 会堵死子进程；
 * 2) 必须有超时（首次 su 会弹授权框，用户不理就永远不返回）；
 * 3) 超时后要 destroy，不能只放弃等待，否则每超时一次留一个僵尸 root 进程。
 */
object RootShell {

    fun interface Callback {
        fun onResult(r: Result)
    }

    data class Result(
        @JvmField val code: Int,
        @JvmField val out: String?,
        @JvmField val err: String?,
        @JvmField val timeout: Boolean,
        @JvmField val ms: Long
    ) {
        fun ok(): Boolean = !timeout && code == 0

        fun why(): String {
            if (timeout) return "执行超时"
            val e = err?.trim().orEmpty()
            return if (e.isNotEmpty()) e else "退出码 $code"
        }

        fun firstLine(): String {
            val o = out?.trim().orEmpty()
            val nl = o.indexOf('\n')
            return if (nl < 0) o else o.substring(0, nl)
        }
    }

    private const val MAX_OUTPUT_BYTES = 512 * 1024

    private val POOL = Executors.newCachedThreadPool { r ->
        Thread(r, "sf-root").apply { isDaemon = true }
    }

    private val TIMER = Executors.newSingleThreadScheduledExecutor { r ->
        Thread(r, "sf-root-timer").apply { isDaemon = true }
    }

    /**
     * 不能只写 "su" 让 PATH 去解析：KernelSU 的 su_compat 在内核拦 execve，
     * 拦的是绝对路径；`/system/bin/su` 在应用 mount namespace 里可能 stat 不到。
     */
    private val SU_PATHS = arrayOf(
        "/system/bin/su", "/system/xbin/su", "/sbin/su", "/debug_ramdisk/su", "su",
        "/data/adb/ksu/bin/su", "/data/adb/ap/bin/su", "/data/adb/magisk/su"
    )

    private val SHELL_LOCK = Any()
    private val CMD_SEQ = AtomicInteger(0)

    @Volatile
    private var sSuPath: String? = null

    @Volatile
    private var sSession: PersistentShell? = null

    @Volatile
    private var sInteractiveSupported = true

    @JvmStatic
    fun exec(cmd: String, timeoutMs: Long, cb: Callback?) {
        POOL.execute {
            val r = execSync(cmd, timeoutMs)
            cb?.onResult(r)
        }
    }

    /** 同步执行。不要在主线程调用。 */
    @JvmStatic
    fun execSync(cmd: String, timeoutMs: Long): Result {
        val t0 = System.currentTimeMillis()
        if (sInteractiveSupported) {
            for (attempt in 0..1) {
                val shell = tryGetSession()
                if (shell == null) break
                val r = shell.run(cmd, timeoutMs, t0)
                if (r != null) return r
                if (attempt == 0 && !sInteractiveSupported) break
                val elapsed = System.currentTimeMillis() - t0
                if (elapsed >= timeoutMs) {
                    return Result(-1, "", "执行超时", true, elapsed)
                }
            }
        }
        return execSyncOneShot(cmd, timeoutMs, t0)
    }

    private fun tryGetSession(): PersistentShell? {
        synchronized(SHELL_LOCK) {
            sSession?.let {
                if (it.isAlive()) return it
                it.close()
                sSession = null
            }
            val order = sSuPath?.let { arrayOf(it) } ?: SU_PATHS
            for (su in order) {
                try {
                    val p = ProcessBuilder(su).start()
                    sSuPath = su
                    return PersistentShell(p).also { sSession = it }
                } catch (_: Exception) {
                }
            }
            return null
        }
    }

    private fun dropSession(shell: PersistentShell, disableInteractiveIfUnused: Boolean) {
        synchronized(SHELL_LOCK) {
            if (disableInteractiveIfUnused && shell.completedCommands == 0) {
                sInteractiveSupported = false
            }
            if (sSession === shell) {
                sSession = null
            }
        }
        shell.close()
    }

    private fun execSyncOneShot(cmd: String, timeoutMs: Long, t0: Long): Result {
        var p: Process? = null
        var outG: StreamGobbler? = null
        var errG: StreamGobbler? = null
        var lastErr: String? = null

        val order = sSuPath?.let { arrayOf(it) } ?: SU_PATHS
        for (su in order) {
            try {
                p = ProcessBuilder(su, "-c", cmd).start()
                sSuPath = su
                break
            } catch (e: Exception) {
                lastErr = su + ": " + e.message
            }
        }
        if (p == null) {
            Log.e("sf-root", "起不来 su：$lastErr")
            return Result(-1, "", "su 不可用：$lastErr", false, System.currentTimeMillis() - t0)
        }

        try {
            outG = StreamGobbler(p.inputStream).also { it.start() }
            errG = StreamGobbler(p.errorStream).also { it.start() }

            val fp = p
            val killed = AtomicBoolean(false)
            val killer: ScheduledFuture<*> = TIMER.schedule({
                killed.set(true)
                try {
                    fp.destroy()
                } catch (ignored: Throwable) {
                }
            }, timeoutMs, TimeUnit.MILLISECONDS)

            val code: Int
            try {
                code = p.waitFor()
            } finally {
                killer.cancel(false)
            }
            outG.join(2000)
            errG.join(2000)

            return Result(
                code, outG.text(), errG.text(), killed.get(),
                System.currentTimeMillis() - t0
            )
        } catch (e: InterruptedException) {
            Thread.currentThread().interrupt()
            return Result(
                -1, outG?.text() ?: "", "被中断", false,
                System.currentTimeMillis() - t0
            )
        } catch (e: Exception) {
            return Result(
                -1, outG?.text() ?: "", e.message ?: e.toString(), false,
                System.currentTimeMillis() - t0
            )
        } finally {
            try {
                p.destroy()
            } catch (ignored: Throwable) {
            }
        }
    }

    /** 是否已经拿到 root（会触发一次授权框）。 */
    @JvmStatic
    fun haveRoot(): Boolean {
        val r = execSync("id", 60000)
        return r.ok() && r.out?.contains("uid=0") == true
    }

    private class ActiveCmd(val endToken: String) {
        val out = ByteArrayOutputStream()
        val err = ByteArrayOutputStream()
        val outDone = CountDownLatch(1)
        val errDone = CountDownLatch(1)

        @Volatile
        var code = -1

        @Volatile
        var broken = false
    }

    private class PersistentShell(private val process: Process) {
        private val execLock = Any()
        private val stdin: OutputStream = process.outputStream
        private val closed = AtomicBoolean(false)

        @Volatile
        var completedCommands = 0

        @Volatile
        private var currentCmd: ActiveCmd? = null

        private val outReader = Thread({
            drainLoop(process.inputStream, isOut = true)
        }, "sf-su-out").apply { isDaemon = true; start() }

        private val errReader = Thread({
            drainLoop(process.errorStream, isOut = false)
        }, "sf-su-err").apply { isDaemon = true; start() }

        fun isAlive(): Boolean {
            if (closed.get()) return false
            return try {
                process.exitValue()
                false
            } catch (_: IllegalThreadStateException) {
                true
            }
        }

        fun run(cmd: String, timeoutMs: Long, t0: Long): Result? {
            synchronized(execLock) {
                if (!isAlive()) return null

                val seq = CMD_SEQ.incrementAndGet()
                val nonce = java.lang.Long.toHexString(System.nanoTime())
                val tok = "__SF_END_${seq}_${nonce}__"
                var eof = "__SF_EOF_${seq}_${nonce}__"
                while (cmd.contains(eof) || cmd.contains(tok)) {
                    eof += "_X"
                }

                val active = ActiveCmd(tok)
                currentCmd = active

                val killer: ScheduledFuture<*> = TIMER.schedule({
                    active.broken = true
                    close()
                    active.outDone.countDown()
                    active.errDone.countDown()
                }, timeoutMs, TimeUnit.MILLISECONDS)

                try {
                    val script = StringBuilder(cmd.length + 256)
                    script.append("_sf_c=$(cat <<'").append(eof).append("'\n")
                    script.append(cmd)
                    if (!cmd.endsWith('\n')) script.append('\n')
                    script.append(eof).append('\n')
                    script.append(")\n")
                    script.append("sh -c \"\$_sf_c\" </dev/null\n")
                    script.append("_sf_rc=\$?\n")
                    script.append("printf '%s:%d\\n' '").append(tok).append("' \"\$_sf_rc\"\n")
                    script.append("printf '%s\\n' '").append(tok).append("' >&2\n")

                    synchronized(stdin) {
                        stdin.write(script.toString().toByteArray(StandardCharsets.UTF_8))
                        stdin.flush()
                    }

                    val elapsedSoFar = System.currentTimeMillis() - t0
                    val rem = (timeoutMs - elapsedSoFar).coerceAtLeast(1L)
                    val okOut = active.outDone.await(rem, TimeUnit.MILLISECONDS)
                    val rem2 = (timeoutMs - (System.currentTimeMillis() - t0)).coerceAtLeast(1L)
                    val okErr = okOut && active.errDone.await(rem2, TimeUnit.MILLISECONDS)

                    killer.cancel(false)

                    if (active.broken) {
                        dropSession(this, disableInteractiveIfUnused = false)
                        return Result(
                            -1,
                            String(active.out.toByteArray(), StandardCharsets.UTF_8),
                            "执行超时",
                            true,
                            System.currentTimeMillis() - t0
                        )
                    }
                    if (!okOut || !okErr || active.code == Int.MIN_VALUE) {
                        dropSession(this, disableInteractiveIfUnused = true)
                        return null
                    }
                    completedCommands++
                    return Result(
                        active.code,
                        String(active.out.toByteArray(), StandardCharsets.UTF_8),
                        String(active.err.toByteArray(), StandardCharsets.UTF_8),
                        false,
                        System.currentTimeMillis() - t0
                    )
                } catch (e: InterruptedException) {
                    killer.cancel(false)
                    dropSession(this, disableInteractiveIfUnused = false)
                    Thread.currentThread().interrupt()
                    return Result(
                        -1,
                        String(active.out.toByteArray(), StandardCharsets.UTF_8),
                        "被中断",
                        false,
                        System.currentTimeMillis() - t0
                    )
                } catch (_: IOException) {
                    killer.cancel(false)
                    dropSession(this, disableInteractiveIfUnused = true)
                    return null
                } finally {
                    killer.cancel(false)
                    currentCmd = null
                }
            }
        }

        private fun drainLoop(stream: InputStream, isOut: Boolean) {
            val line = ByteArrayOutputStream(256)
            val buf = ByteArray(4096)
            try {
                while (!closed.get()) {
                    val n = stream.read(buf)
                    if (n <= 0) break
                    for (i in 0 until n) {
                        val b = buf[i].toInt() and 0xFF
                        if (b == '\n'.code) {
                            processLine(line.toByteArray(), hasNewline = true, isOut = isOut)
                            line.reset()
                        } else {
                            line.write(b)
                        }
                    }
                }
            } catch (_: IOException) {
            } catch (_: Exception) {
            } finally {
                if (line.size() > 0) {
                    processLine(line.toByteArray(), hasNewline = false, isOut = isOut)
                }
                val cmd = currentCmd
                if (cmd != null) {
                    if (cmd.code == -1) cmd.code = Int.MIN_VALUE
                    cmd.outDone.countDown()
                    cmd.errDone.countDown()
                }
                try {
                    stream.close()
                } catch (_: IOException) {
                }
            }
        }

        private fun processLine(raw: ByteArray, hasNewline: Boolean, isOut: Boolean) {
            val cmd = currentCmd ?: return
            val tokBytes = cmd.endToken.toByteArray(StandardCharsets.UTF_8)
            val s = String(raw, StandardCharsets.UTF_8)
            val idx = s.indexOf(cmd.endToken)
            if (idx >= 0) {
                if (idx > 0) {
                    val prefixBytes = s.substring(0, idx).toByteArray(StandardCharsets.UTF_8)
                    val target = if (isOut) cmd.out else cmd.err
                    appendLimited(target, prefixBytes, prefixBytes.size, appendNl = false)
                }
                if (isOut) {
                    val suffix = s.substring(idx + cmd.endToken.length)
                    cmd.code = if (suffix.startsWith(":")) {
                        suffix.substring(1).trim().toIntOrNull() ?: 0
                    } else 0
                    cmd.outDone.countDown()
                } else {
                    cmd.errDone.countDown()
                }
                return
            }
            if (tokBytes.isNotEmpty()) {
                val target = if (isOut) cmd.out else cmd.err
                appendLimited(target, raw, raw.size, appendNl = hasNewline)
            }
        }

        private fun appendLimited(
            buf: ByteArrayOutputStream,
            data: ByteArray,
            len: Int,
            appendNl: Boolean
        ) {
            val avail = MAX_OUTPUT_BYTES - buf.size()
            if (avail > 0) {
                val n = minOf(len, avail)
                if (n > 0) buf.write(data, 0, n)
                if (appendNl && buf.size() < MAX_OUTPUT_BYTES) buf.write('\n'.code)
            }
        }

        fun close() {
            if (!closed.compareAndSet(false, true)) return
            try {
                stdin.close()
            } catch (_: IOException) {
            }
            try {
                process.destroy()
            } catch (_: Throwable) {
            }
            try {
                process.destroyForcibly()
            } catch (_: Throwable) {
            }
        }
    }

    private class StreamGobbler(private val input: InputStream) : Thread() {
        private val buf = ByteArrayOutputStream()

        init {
            isDaemon = true
        }

        override fun run() {
            val b = ByteArray(4096)
            try {
                while (true) {
                    val n = input.read(b)
                    if (n <= 0) break
                    // 只留最后 512KB：日志类命令可能吐很多
                    if (buf.size() < MAX_OUTPUT_BYTES) buf.write(b, 0, n)
                }
            } catch (ignored: Exception) {
            } finally {
                try {
                    input.close()
                } catch (ignored: Exception) {
                }
            }
        }

        fun text(): String = String(buf.toByteArray())
    }
}
