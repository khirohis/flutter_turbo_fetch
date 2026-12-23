package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import org.chromium.net.CronetEngine
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

/**
 * Lazily initialized, process-lifetime [CronetEngine] manager supporting optional host-provided
 * factory customization.
 *
 * The engine is created once on the first request (on a background thread invoked by
 * [CronetTurboHttpExecutor]) and retained for the lifetime of the process without calling
 * [CronetEngine.shutdown] on Flutter engine detach, allowing host apps to safely share an existing
 * [CronetEngine] instance.
 */
internal class CronetClientManager(
    private val defaultRawBuilderProvider: (Context) -> CronetEngine.Builder = ::createRawBuilder
) {
    private class InitAttempt(
        val ownerThread: Thread
    ) {
        var result: CronetEngine? = null
        var error: Throwable? = null
        var finished: Boolean = false
    }

    private val stateLock = ReentrantLock()
    private val initCondition = stateLock.newCondition()

    @Volatile
    private var appContext: Context? = null

    @Volatile
    private var engine: CronetEngine? = null

    private var currentAttempt: InitAttempt? = null

    private var customFactory: CronetEngineFactory? = null

    private var rawBuilderProviderOverride: ((Context) -> CronetEngine.Builder)? = null

    internal val isInitialized: Boolean
        get() = engine != null

    fun ensureReady(context: Context?) {
        if (context != null) {
            appContext = context.applicationContext ?: context
        }
    }

    fun setEngineFactory(factory: CronetEngineFactory?) {
        stateLock.withLock {
            if (engine != null || currentAttempt != null) {
                throw IllegalStateException(
                    "CronetEngine has already been initialized or is currently initializing. " +
                        "Call FlutterTurboFetchCronet.setEngineFactory() in Application.onCreate() before the first request."
                )
            }
            customFactory = factory
        }
    }

    fun tryAcquireIfInitialized(): CronetEngine? = engine

    fun acquireEngine(): CronetEngine {
        engine?.let { return it }

        val myAttempt: InitAttempt
        val isLeader: Boolean
        val activeFactory: CronetEngineFactory?
        val rawBuilderProvider: ((Context) -> CronetEngine.Builder)?
        var interrupted = false

        stateLock.withLock {
            engine?.let { return it }
            val existing = currentAttempt
            if (existing == null) {
                myAttempt = InitAttempt(Thread.currentThread())
                currentAttempt = myAttempt
                isLeader = true
                activeFactory = customFactory ?: defaultEngineFactory
                rawBuilderProvider = rawBuilderProviderOverride ?: defaultRawBuilderProvider
            } else {
                if (existing.ownerThread === Thread.currentThread()) {
                    throw IllegalStateException(
                        "Reentrant CronetEngine initialization detected inside CronetEngineFactory.create()."
                    )
                }
                myAttempt = existing
                isLeader = false
                activeFactory = null
                rawBuilderProvider = null
                while (!myAttempt.finished) {
                    try {
                        initCondition.await()
                    } catch (_: InterruptedException) {
                        interrupted = true
                    }
                }
            }
        }
        if (interrupted) {
            Thread.currentThread().interrupt()
        }

        if (!isLeader) {
            myAttempt.result?.let { return it }
            throw myAttempt.error ?: IllegalStateException("CronetEngine initialization failed.")
        }

        // Run builder & host factory outside stateLock so concurrent/reentrant setEngineFactory never deadlocks.
        val created = try {
            val ctx = appContext
                ?: throw IllegalStateException("CronetClientManager is not initialized with a Context.")
            val rawBuilder = rawBuilderProvider!!.invoke(ctx)
            val configuredBuilder = configureDefaultBuilder(rawBuilder)
            activeFactory!!.create(configuredBuilder)
        } catch (t: Throwable) {
            stateLock.withLock {
                myAttempt.error = t
                myAttempt.finished = true
                if (currentAttempt === myAttempt) {
                    currentAttempt = null
                }
                initCondition.signalAll()
            }
            throw t
        }

        stateLock.withLock {
            engine = created
            myAttempt.result = created
            myAttempt.finished = true
            if (currentAttempt === myAttempt) {
                currentAttempt = null
            }
            initCondition.signalAll()
        }
        return created
    }

    internal fun setRawBuilderProviderForTesting(provider: ((Context) -> CronetEngine.Builder)?) {
        stateLock.withLock {
            rawBuilderProviderOverride = provider
        }
    }

    internal fun resetForTesting() {
        stateLock.withLock {
            engine = null
            currentAttempt?.let {
                it.error = IllegalStateException("CronetClientManager reset for testing.")
                it.finished = true
            }
            currentAttempt = null
            customFactory = null
            appContext = null
            rawBuilderProviderOverride = null
            initCondition.signalAll()
        }
    }

    companion object {
        private val defaultEngineFactory = CronetEngineFactory { defaultBuilder ->
            defaultBuilder.build()
        }

        internal val shared: CronetClientManager = CronetClientManager()

        internal fun resetSharedForTesting() {
            shared.resetForTesting()
        }

        private fun createRawBuilder(context: Context): CronetEngine.Builder =
            CronetEngine.Builder(context)

        private fun configureDefaultBuilder(builder: CronetEngine.Builder): CronetEngine.Builder =
            builder
                .enableHttp2(true)
                .enableQuic(false)
    }
}
