package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import org.chromium.net.CronetEngine
import org.chromium.net.NetworkException
import java.util.concurrent.Executor
import java.util.concurrent.ExecutorService
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.locks.ReentrantLock
import kotlin.concurrent.withLock

internal fun createDefaultTurboHttpExecutor(): TurboHttpExecutor =
    CronetTurboHttpExecutor(CronetClientManager.shared)

/**
 * Cronet-backed [TurboHttpExecutor] orchestrating irreversible lifecycle tracking, pre-flight
 * validation, asynchronous engine initialization, in-flight call management, and deterministic
 * callback/timer/buffer resource cleanup.
 */
internal class CronetTurboHttpExecutor(
    private val clientManager: CronetClientManager = CronetClientManager.shared,
    private val callbackExecutor: Executor? = null,
    private val timerScheduler: CronetTimerScheduler = ScheduledCronetTimerScheduler()
) : TurboHttpExecutor {
    private val lifecycleLock = ReentrantLock()
    private val drainedCondition = lifecycleLock.newCondition()
    private val activeCalls = HashMap<String, MutableList<CronetActiveCall>>()
    private val bufferPool = CronetDirectByteBufferPool(READ_BUFFER_SIZE, MAX_POOLED_BUFFERS)
    private var shuttingDown: Boolean = false
    private var timerAndPoolClosed: Boolean = false
    private var inFlightCompletions: Int = 0
    private var inFlightNativeCallbacks: Int = 0
    private var ownedCallbackExecutor: ExecutorService? = null
    private val callbackThreadDepth = ThreadLocal<Int>()

    internal val activeCallCount: Int
        get() = lifecycleLock.withLock {
            activeCalls.values.sumOf { it.size }
        }

    internal val pooledBufferCount: Int
        get() = bufferPool.size

    internal val isOwnedCallbackExecutorShutdown: Boolean
        get() = lifecycleLock.withLock {
            ownedCallbackExecutor?.isShutdown ?: true
        }

    internal fun hasActiveCall(requestId: String): Boolean = lifecycleLock.withLock {
        activeCalls[requestId]?.isNotEmpty() == true
    }

    private fun ensureCallbackExecutorLocked(): Executor {
        callbackExecutor?.let { return it }
        val current = ownedCallbackExecutor
        if (current != null && !current.isShutdown) {
            return current
        }
        val created = createBoundedCallbackExecutor()
        ownedCallbackExecutor = created
        return created
    }

    private fun removeActiveCallLocked(call: CronetActiveCall) {
        val entries = activeCalls[call.request.requestId] ?: return
        val iterator = entries.iterator()
        while (iterator.hasNext()) {
            if (iterator.next() === call) {
                iterator.remove()
                break
            }
        }
        if (entries.isEmpty()) {
            activeCalls.remove(call.request.requestId)
        }
    }

    /**
     * Releases timer/buffer resources once all Dart completions have drained, and shuts down
     * [ownedCallbackExecutor] only after all started Cronet requests have also delivered their
     * terminal native callback (`onSucceeded` / `onFailed` / `onCanceled`).
     */
    private fun releaseShutdownResourcesIfDrained() {
        var shouldCloseTimerAndPool = false
        var executorToShutdown: ExecutorService? = null
        lifecycleLock.withLock {
            if (!shuttingDown) {
                return
            }
            if (inFlightCompletions == 0 && !timerAndPoolClosed) {
                timerAndPoolClosed = true
                shouldCloseTimerAndPool = true
            }
            if (inFlightCompletions == 0 && inFlightNativeCallbacks == 0) {
                executorToShutdown = ownedCallbackExecutor
                ownedCallbackExecutor = null
            }
        }
        if (shouldCloseTimerAndPool) {
            timerScheduler.shutdown()
            bufferPool.close()
        }
        executorToShutdown?.shutdown()
    }

    // -------------------------------------------------------------------------
    // Lifecycle & Call Management
    // -------------------------------------------------------------------------

    private inline fun <T> withReentrantShutdownGuard(block: () -> T): T {
        val depth = callbackThreadDepth.get() ?: 0
        callbackThreadDepth.set(depth + 1)
        return try {
            block()
        } finally {
            if (depth == 0) {
                callbackThreadDepth.remove()
            } else {
                callbackThreadDepth.set(depth)
            }
        }
    }

    override fun ensureReady(context: Context?) {
        clientManager.ensureReady(context)
    }

    override fun shutdown() {
        val toCancel = lifecycleLock.withLock {
            shuttingDown = true
            val collected = ArrayList<CronetActiveCall>()
            for (entries in activeCalls.values) {
                collected.addAll(entries)
            }
            activeCalls.clear()
            collected
        }

        for (call in toCancel) {
            call.cancel()
        }

        // Avoid self-deadlock when shutdown() is re-entered from inside a completion callback.
        if ((callbackThreadDepth.get() ?: 0) > 0) {
            releaseShutdownResourcesIfDrained()
            return
        }

        var interrupted = false
        lifecycleLock.withLock {
            while (inFlightCompletions > 0) {
                try {
                    drainedCondition.await()
                } catch (_: InterruptedException) {
                    interrupted = true
                }
            }
        }
        releaseShutdownResourcesIfDrained()
        if (interrupted) {
            Thread.currentThread().interrupt()
        }
    }

    override fun cancel(requestId: String) {
        if (requestId.isEmpty()) {
            return
        }
        val toCancel = lifecycleLock.withLock {
            activeCalls.remove(requestId) ?: return
        }
        for (call in toCancel) {
            call.cancel()
        }
    }

    // -------------------------------------------------------------------------
    // Request Execution Pipeline
    // -------------------------------------------------------------------------

    override fun execute(
        request: TurboHttpRequest,
        onResult: (TurboHttpResponse) -> Unit
    ) {
        // 1. Shutdown check precedes validation, unsupported checks, and engine initialization.
        val isAlreadyShutdown = lifecycleLock.withLock { shuttingDown }
        if (isAlreadyShutdown) {
            onResult(
                TurboHttpResponse(
                    errorCode = "cancel",
                    errorMessage = "Executor has been shut down."
                )
            )
            return
        }

        // 2. Shared + Cronet-specific pre-flight validation.
        val validatedRequest = try {
            CronetRequestValidator.validateAndNormalize(request)
        } catch (e: IllegalArgumentException) {
            onResult(
                TurboHttpResponse(
                    errorCode = "connectionError",
                    errorMessage = e.message ?: "Invalid HTTP request parameters."
                )
            )
            return
        }

        // 3. Engine-specific unsupported configuration check (after pre-flight validation).
        if (request.allowBadCertificates) {
            onResult(
                TurboHttpResponse(
                    errorCode = "unknown",
                    errorMessage = "allowBadCertificates is not supported by the Android Cronet engine. " +
                        "Configure Android Network Security Config for development certificates, or use the OkHttp3 engine."
                )
            )
            return
        }

        // 4. Register active call and acquire callback executor atomically under lifecycleLock.
        val activeCall = CronetActiveCall(
            request = request,
            normalizedMethod = validatedRequest.method,
            bufferPool = bufferPool,
            timerScheduler = timerScheduler,
            onComplete = { call, response ->
                lifecycleLock.withLock {
                    removeActiveCallLocked(call)
                }
                try {
                    withReentrantShutdownGuard {
                        onResult(response)
                    }
                } finally {
                    val shouldReleaseResources = lifecycleLock.withLock {
                        inFlightCompletions--
                        if (inFlightCompletions == 0) {
                            drainedCondition.signalAll()
                            shuttingDown
                        } else {
                            false
                        }
                    }
                    if (shouldReleaseResources) {
                        releaseShutdownResourcesIfDrained()
                    }
                }
            },
            onNativeStarted = {
                lifecycleLock.withLock {
                    inFlightNativeCallbacks++
                }
            },
            onNativeTerminal = {
                val shouldCheckShutdown = lifecycleLock.withLock {
                    inFlightNativeCallbacks--
                    shuttingDown && inFlightNativeCallbacks == 0 && inFlightCompletions == 0
                }
                if (shouldCheckShutdown) {
                    releaseShutdownResourcesIfDrained()
                }
            }
        )

        val executor: Executor = lifecycleLock.withLock {
            if (shuttingDown) {
                null
            } else {
                activeCalls.getOrPut(request.requestId) { ArrayList(1) }.add(activeCall)
                inFlightCompletions++
                ensureCallbackExecutorLocked()
            }
        } ?: run {
            onResult(
                TurboHttpResponse(
                    errorCode = "cancel",
                    errorMessage = "Executor has been shut down."
                )
            )
            return
        }

        // 5. Pre-start cancel check prevents unnecessary engine init / UrlRequest creation.
        if (activeCall.isCanceledOrCompleted) {
            activeCall.failAndRelease("cancel", "Request was cancelled.")
            return
        }

        val fastEngine = clientManager.tryAcquireIfInitialized()
        if (fastEngine != null) {
            startRequestWithEngine(activeCall, validatedRequest, fastEngine, executor)
        } else {
            startWithAsyncEngineInit(activeCall, validatedRequest, executor)
        }
    }

    private fun startWithAsyncEngineInit(
        activeCall: CronetActiveCall,
        validatedRequest: ValidatedCronetRequest,
        executor: Executor
    ) {
        try {
            executor.execute {
                if (activeCall.isCanceledOrCompleted) {
                    activeCall.failAndRelease("cancel", "Request was cancelled.")
                    return@execute
                }
                val engine = try {
                    withReentrantShutdownGuard {
                        clientManager.acquireEngine()
                    }
                } catch (t: Throwable) {
                    if (activeCall.isCanceledOrCompleted) {
                        activeCall.failAndRelease("cancel", "Request was cancelled.")
                    } else {
                        activeCall.failAndRelease("unknown", t.message ?: "Failed to initialize CronetEngine.")
                    }
                    return@execute
                }
                if (activeCall.isCanceledOrCompleted) {
                    activeCall.failAndRelease("cancel", "Request was cancelled.")
                    return@execute
                }
                startRequestWithEngine(activeCall, validatedRequest, engine, executor)
            }
        } catch (t: Throwable) {
            activeCall.failAndRelease("unknown", t.message ?: "Failed to schedule Cronet request.")
        }
    }

    private fun startRequestWithEngine(
        activeCall: CronetActiveCall,
        validatedRequest: ValidatedCronetRequest,
        engine: CronetEngine,
        executor: Executor
    ) {
        val urlRequest = try {
            val builder = engine.newUrlRequestBuilder(
                validatedRequest.url,
                activeCall.callback,
                executor
            ).apply {
                setHttpMethod(validatedRequest.method)
                for ((key, value) in validatedRequest.headers) {
                    addHeader(key, value)
                }
                if (validatedRequest.body != null) {
                    setUploadDataProvider(
                        activeCall.createUploadProvider(validatedRequest.body),
                        executor
                    )
                }
            }
            builder.build()
        } catch (e: IllegalArgumentException) {
            if (activeCall.isCanceledOrCompleted) {
                activeCall.failAndRelease("cancel", "Request was cancelled.")
            } else {
                activeCall.failAndRelease("connectionError", e.message ?: "Failed to build Cronet UrlRequest.")
            }
            return
        } catch (t: Throwable) {
            if (activeCall.isCanceledOrCompleted) {
                activeCall.failAndRelease("cancel", "Request was cancelled.")
            } else {
                activeCall.failAndRelease("unknown", t.message ?: "Failed to build Cronet UrlRequest.")
            }
            return
        }

        activeCall.start(urlRequest)
    }

    internal fun classifyNetworkException(e: NetworkException, phase: RequestPhase): String =
        CronetErrorClassifier.classify(e, phase)

    companion object {
        private const val READ_BUFFER_SIZE = 64 * 1024
        private const val MAX_POOLED_BUFFERS = 16

        private fun createBoundedCallbackExecutor(): ExecutorService {
            val maxThreads = Runtime.getRuntime().availableProcessors().coerceIn(2, 4)
            return ThreadPoolExecutor(
                maxThreads,
                maxThreads,
                30L,
                TimeUnit.SECONDS,
                LinkedBlockingQueue()
            ) { runnable ->
                Thread(runnable, "turbo-fetch-cronet-callback").apply {
                    isDaemon = true
                }
            }.apply {
                allowCoreThreadTimeOut(true)
            }
        }
    }
}
