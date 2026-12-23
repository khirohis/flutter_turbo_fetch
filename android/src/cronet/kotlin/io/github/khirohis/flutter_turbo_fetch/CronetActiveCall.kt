package io.github.khirohis.flutter_turbo_fetch

import org.chromium.net.CronetException
import org.chromium.net.NetworkException
import org.chromium.net.UploadDataProvider
import org.chromium.net.UploadDataSink
import org.chromium.net.UrlRequest
import org.chromium.net.UrlResponseInfo
import java.nio.ByteBuffer
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference

/**
 * Per-request Cronet execution state machine managing phase timers, watchdog idle timeout,
 * direct [ByteBuffer] lease, upload streaming, and one-shot response body aggregation.
 */
internal class CronetActiveCall(
    val request: TurboHttpRequest,
    private val normalizedMethod: String,
    private val bufferPool: CronetDirectByteBufferPool,
    private val timerScheduler: CronetTimerScheduler,
    private val onComplete: (CronetActiveCall, TurboHttpResponse) -> Unit,
    private val onNativeStarted: () -> Unit = {},
    private val onNativeTerminal: () -> Unit = {}
) {
    private val completed = AtomicBoolean(false)
    private val nativeTerminalReported = AtomicBoolean(false)
    private val urlRequestRef = AtomicReference<UrlRequest?>()
    private val leasedBufferRef = AtomicReference<ByteBuffer?>()
    private val lifecycleLock = Any()
    private val timerLock = Any()
    @Volatile
    private var cancelRequested = false
    private var starting = false
    private var started = false
    private var currentTimer: CronetTimerHandle? = null
    private var timerGeneration: Long = 0L
    private var receiveWatchdogActive = false

    @Volatile
    private var phase: RequestPhase = RequestPhase.CONNECTING

    @Volatile
    private var lastReceiveActivityMs: Long = 0L

    private val bodyAccumulator = ResponseBodyAccumulator()
    private val maxResponseBytes: Long? = request.maxResponseBytes?.coerceAtLeast(0L)
    private val hasInitialBody: Boolean = request.body != null && request.body.isNotEmpty()

    val isCompleted: Boolean
        get() = completed.get()

    val isCanceledOrCompleted: Boolean
        get() = synchronized(lifecycleLock) { cancelRequested || completed.get() }

    private fun reportNativeTerminalOnce() {
        if (nativeTerminalReported.compareAndSet(false, true)) {
            onNativeTerminal()
        }
    }

    fun start(urlRequest: UrlRequest) {
        val shouldStart = synchronized(lifecycleLock) {
            if (completed.get() || cancelRequested) {
                false
            } else {
                urlRequestRef.set(urlRequest)
                starting = true
                true
            }
        }
        if (!shouldStart) {
            releaseResources()
            return
        }

        // Register native lifecycle before arming timers or starting urlRequest so an immediate
        // timer fire + concurrent shutdown cannot shut down ownedCallbackExecutor before start().
        onNativeStarted()

        synchronized(lifecycleLock) {
            if (!completed.get() && !cancelRequested) {
                armConnectOrTtfbTimer(expectBodyUpload = hasInitialBody)
            }
        }

        try {
            urlRequest.start()
        } catch (t: Throwable) {
            val canceled = synchronized(lifecycleLock) {
                starting = false
                cancelRequested
            }
            if (canceled) {
                failAndRelease("cancel", "Request was cancelled.")
            } else {
                failAndRelease("unknown", t.message ?: "Failed to start Cronet UrlRequest.")
            }
            reportNativeTerminalOnce()
            return
        }

        val needCancelAfterStart = synchronized(lifecycleLock) {
            starting = false
            started = true
            cancelRequested
        }
        if (needCancelAfterStart) {
            urlRequest.cancel()
        }
    }

    fun releaseResources() {
        leasedBufferRef.getAndSet(null)?.let { bufferPool.release(it) }
    }

    fun createUploadProvider(bodyBytes: ByteArray): UploadDataProvider =
        TrackingUploadDataProvider(bodyBytes)

    private fun replaceTimer(delayMs: Long?, isReceiveWatchdog: Boolean = false, onTimeout: () -> Unit) {
        synchronized(timerLock) {
            currentTimer?.cancel()
            currentTimer = null
            val generation = ++timerGeneration
            if (!completed.get() && !cancelRequested && delayMs != null && delayMs > 0L) {
                receiveWatchdogActive = isReceiveWatchdog
                currentTimer = timerScheduler.schedule(delayMs) {
                    val isCurrent = synchronized(timerLock) {
                        !completed.get() && !cancelRequested && generation == timerGeneration
                    }
                    if (isCurrent) {
                        onTimeout()
                    }
                }
            } else {
                receiveWatchdogActive = false
            }
        }
    }

    fun cancelTimer() {
        replaceTimer(null) {}
    }

    fun schedulePhaseTimer(delayMs: Long?, errorCode: String, message: String) {
        replaceTimer(delayMs, isReceiveWatchdog = false) {
            fail(errorCode, message)
            requestCancelUrlRequest()
        }
    }

    private fun armConnectOrTtfbTimer(expectBodyUpload: Boolean) {
        phase = RequestPhase.CONNECTING
        val connectMs = request.connectTimeoutMs
        if (connectMs != null && connectMs > 0L) {
            schedulePhaseTimer(
                delayMs = connectMs,
                errorCode = "connectionTimeout",
                message = "Connection timed out after ${connectMs}ms."
            )
            return
        }
        if (!expectBodyUpload) {
            // Policy 3-A: bodyless request (or body-dropping redirect hop) with unset connectTimeout
            // arms receiveTimeout up-front to prevent indefinite TTFB hang.
            startReceiveWatchdog(forceRearm = true)
            return
        }
        // S-6a: body request (including 307/308 body-preserving hop) with unset connectTimeout
        // pre-arms sendTimeout (or receiveTimeout when sendTimeout is also unset) to prevent
        // indefinite connect/TLS stall before TrackingUploadDataProvider.read() is invoked.
        val sendMs = request.sendTimeoutMs
        if (sendMs != null && sendMs > 0L) {
            schedulePhaseTimer(
                delayMs = sendMs,
                errorCode = "sendTimeout",
                message = "Request send timed out after ${sendMs}ms."
            )
        } else {
            startReceiveWatchdog(forceRearm = true)
        }
    }

    fun startReceiveWatchdog(forceRearm: Boolean = false) {
        val timeoutMs = request.receiveTimeoutMs
        if (timeoutMs == null || timeoutMs <= 0L) {
            cancelTimer()
            return
        }
        lastReceiveActivityMs = timerScheduler.nowMs()
        if (!forceRearm) {
            synchronized(timerLock) {
                if (receiveWatchdogActive && currentTimer != null) {
                    // Reuse already-armed receive watchdog (e.g. pre-armed for bodyless TTFB)
                    // without unnecessary cancel/reschedule churn.
                    return
                }
            }
        }
        scheduleReceiveWatchdog(timeoutMs, timeoutMs)
    }

    private fun scheduleReceiveWatchdog(timeoutMs: Long, delayMs: Long) {
        replaceTimer(delayMs, isReceiveWatchdog = true) {
            if (completed.get()) {
                return@replaceTimer
            }
            val elapsedMs = (timerScheduler.nowMs() - lastReceiveActivityMs).coerceAtLeast(0L)
            val remainingMs = timeoutMs - elapsedMs
            if (remainingMs > 0L) {
                scheduleReceiveWatchdog(timeoutMs, remainingMs)
            } else {
                fail("receiveTimeout", "Response receive timed out after ${timeoutMs}ms.")
                requestCancelUrlRequest()
            }
        }
    }

    /**
     * Marks the request canceled and cancels the underlying [UrlRequest] only after
     * `urlRequest.start()` has returned (deferring cancellation while `starting == true`).
     * Returns `true` when the request had not yet entered `start()` and must be failed immediately.
     */
    private fun requestCancelUrlRequest(): Boolean {
        var reqToCancel: UrlRequest? = null
        var notYetStarted = false
        synchronized(lifecycleLock) {
            cancelRequested = true
            cancelTimer()
            when {
                started -> reqToCancel = urlRequestRef.get()
                starting -> {
                    // urlRequest.start() is currently in flight and will cancel immediately upon return.
                }
                else -> notYetStarted = true
            }
        }
        reqToCancel?.cancel()
        return notYetStarted
    }

    fun cancel() {
        if (requestCancelUrlRequest()) {
            failAndRelease("cancel", "Request was cancelled.")
        }
    }

    fun finish(response: TurboHttpResponse) {
        if (completed.compareAndSet(false, true)) {
            cancelTimer()
            onComplete(this, response)
        }
    }

    fun fail(errorCode: String, errorMessage: String) {
        finish(TurboHttpResponse(errorCode = errorCode, errorMessage = errorMessage))
    }

    fun failAndRelease(errorCode: String, errorMessage: String) {
        releaseResources()
        fail(errorCode, errorMessage)
    }

    private fun failAndCancel(urlRequest: UrlRequest, errorCode: String, errorMessage: String) {
        fail(errorCode, errorMessage)
        urlRequest.cancel()
    }

    private fun abortIfCompletedOrCanceled(urlRequest: UrlRequest): Boolean {
        if (completed.get()) {
            urlRequest.cancel()
            return true
        }
        if (cancelRequested) {
            failAndRelease("cancel", "Request was cancelled.")
            urlRequest.cancel()
            return true
        }
        return false
    }

    val callback: UrlRequest.Callback = object : UrlRequest.Callback() {
        override fun onRedirectReceived(
            urlRequest: UrlRequest,
            info: UrlResponseInfo,
            newLocationUrl: String
        ) {
            if (abortIfCompletedOrCanceled(urlRequest)) {
                return
            }
            try {
                if (request.followRedirects) {
                    if (!CronetRequestValidator.isAllowedHttpUrl(newLocationUrl)) {
                        failAndCancel(
                            urlRequest,
                            "connectionError",
                            "Disallowed redirect target URL."
                        )
                        return
                    }
                    // Rearm CONNECTING phase and hop timer; 301/302/303 may drop request body on the next hop.
                    val preservesBody = hasInitialBody && (info.httpStatusCode == 307 || info.httpStatusCode == 308)
                    armConnectOrTtfbTimer(expectBodyUpload = preservesBody)
                    urlRequest.followRedirect()
                } else {
                    finish(
                        TurboHttpResponse(
                            statusCode = info.httpStatusCode.toLong(),
                            statusMessage = TurboResponseUtils.sanitizePigeonText(info.httpStatusText),
                            headers = normalizeHeaders(info),
                            body = ByteArray(0)
                        )
                    )
                    urlRequest.cancel()
                }
            } catch (t: Throwable) {
                releaseResources()
                if (cancelRequested) {
                    failAndCancel(urlRequest, "cancel", "Request was cancelled.")
                } else {
                    failAndCancel(urlRequest, "unknown", t.message ?: "Failed to handle Cronet redirect.")
                }
            }
        }

        override fun onResponseStarted(urlRequest: UrlRequest, info: UrlResponseInfo) {
            if (abortIfCompletedOrCanceled(urlRequest)) {
                return
            }
            try {
                phase = RequestPhase.RECEIVING

                val maxBytes = maxResponseBytes
                if (maxBytes != null &&
                    !TurboResponseUtils.shouldSkipContentLengthPreCheck(normalizedMethod, info.httpStatusCode)
                ) {
                    val contentLength = extractStrictContentLength(info)
                    if (contentLength != null && contentLength > maxBytes) {
                        failAndCancel(
                            urlRequest,
                            "maxResponseBytesExceeded",
                            TurboResponseUtils.formatMaxResponseBytesExceededMessage(
                                maxBytes = maxBytes,
                                observedBytes = contentLength,
                                isDeclaredContentLength = true
                            )
                        )
                        return
                    }
                }

                startReceiveWatchdog()

                val readBuffer = bufferPool.acquire()
                leasedBufferRef.set(readBuffer)
                urlRequest.read(readBuffer)
            } catch (t: Throwable) {
                releaseResources()
                if (cancelRequested) {
                    failAndCancel(urlRequest, "cancel", "Request was cancelled.")
                } else {
                    failAndCancel(urlRequest, "unknown", t.message ?: "Failed to start reading Cronet response.")
                }
            }
        }

        override fun onReadCompleted(
            urlRequest: UrlRequest,
            info: UrlResponseInfo,
            byteBuffer: ByteBuffer
        ) {
            if (abortIfCompletedOrCanceled(urlRequest)) {
                return
            }

            try {
                byteBuffer.flip()
                val bytesRead = byteBuffer.remaining()
                val maxBytes = maxResponseBytes
                if (maxBytes != null && bytesRead.toLong() > maxBytes - bodyAccumulator.totalBytes) {
                    val observedBytes = bodyAccumulator.totalBytes + bytesRead.toLong()
                    // Cronet has yielded ownership of byteBuffer in onReadCompleted before the next read().
                    releaseResources()
                    failAndCancel(
                        urlRequest,
                        "maxResponseBytesExceeded",
                        TurboResponseUtils.formatMaxResponseBytesExceededMessage(
                            maxBytes = maxBytes,
                            observedBytes = observedBytes,
                            isDeclaredContentLength = false
                        )
                    )
                    return
                }

                if (bytesRead > 0 && !bodyAccumulator.append(byteBuffer, bytesRead)) {
                    releaseResources()
                    failAndCancel(urlRequest, "unknown", "Response body exceeds maximum ByteArray size")
                    return
                }
                byteBuffer.clear()

                // Record activity timestamp without canceling/re-scheduling timer on every chunk.
                lastReceiveActivityMs = timerScheduler.nowMs()

                urlRequest.read(byteBuffer)
            } catch (t: Throwable) {
                releaseResources()
                if (cancelRequested) {
                    failAndCancel(urlRequest, "cancel", "Request was cancelled.")
                } else {
                    failAndCancel(urlRequest, "unknown", t.message ?: "Failed to process Cronet response chunk.")
                }
            }
        }

        override fun onSucceeded(urlRequest: UrlRequest, info: UrlResponseInfo) {
            try {
                if (completed.get()) {
                    releaseResources()
                    return
                }
                if (cancelRequested) {
                    failAndRelease("cancel", "Request was cancelled.")
                    return
                }
                val bodyBytes = bodyAccumulator.toByteArray()
                val headers = normalizeHeaders(info)
                val statusMessage = TurboResponseUtils.sanitizePigeonText(info.httpStatusText)
                releaseResources()
                if (cancelRequested) {
                    fail("cancel", "Request was cancelled.")
                    return
                }
                finish(
                    TurboHttpResponse(
                        statusCode = info.httpStatusCode.toLong(),
                        statusMessage = statusMessage,
                        headers = headers,
                        body = bodyBytes
                    )
                )
            } catch (t: Throwable) {
                if (cancelRequested) {
                    failAndRelease("cancel", "Request was cancelled.")
                } else {
                    failAndRelease("unknown", t.message ?: "Failed to finalize Cronet response.")
                }
            } finally {
                reportNativeTerminalOnce()
            }
        }

        override fun onFailed(
            urlRequest: UrlRequest,
            info: UrlResponseInfo?,
            error: CronetException?
        ) {
            try {
                if (completed.get()) {
                    releaseResources()
                    return
                }
                if (cancelRequested) {
                    failAndRelease("cancel", "Request was cancelled.")
                    return
                }
                val errorCode = if (error is NetworkException) {
                    CronetErrorClassifier.classify(error, phase)
                } else {
                    "unknown"
                }
                failAndRelease(errorCode, error?.message ?: "Cronet request failed.")
            } finally {
                reportNativeTerminalOnce()
            }
        }

        override fun onCanceled(urlRequest: UrlRequest, info: UrlResponseInfo?) {
            try {
                failAndRelease("cancel", "Request was cancelled.")
            } finally {
                reportNativeTerminalOnce()
            }
        }
    }

    private inner class TrackingUploadDataProvider(
        private val bytes: ByteArray
    ) : UploadDataProvider() {
        private var offset = 0
        private var uploadStarted = false

        override fun getLength(): Long = bytes.size.toLong()

        override fun read(uploadDataSink: UploadDataSink, byteBuffer: ByteBuffer) {
            val remainingBytes = bytes.size - offset
            val toWrite = minOf(byteBuffer.remaining(), remainingBytes)
            if (toWrite > 0) {
                byteBuffer.put(bytes, offset, toWrite)
                offset += toWrite
            }

            if (offset >= bytes.size) {
                uploadStarted = true
                val receiveMs = request.receiveTimeoutMs
                if (receiveMs != null && receiveMs > 0L) {
                    // Policy 3-B1: once all bytes are supplied, transition to receiveTimeout when
                    // configured so slow TTFB after a small body does not false-trigger sendTimeout.
                    phase = RequestPhase.RECEIVING
                    startReceiveWatchdog(forceRearm = true)
                } else {
                    // Policy 3-B1: when receiveTimeout is unset, keep sendTimeout armed so stalled
                    // small-body transmission never hangs indefinitely.
                    phase = RequestPhase.SENDING_BODY
                    schedulePhaseTimer(
                        delayMs = request.sendTimeoutMs,
                        errorCode = "sendTimeout",
                        message = "Request send timed out after ${request.sendTimeoutMs}ms."
                    )
                }
            } else if (!uploadStarted) {
                uploadStarted = true
                phase = RequestPhase.SENDING_BODY
                schedulePhaseTimer(
                    delayMs = request.sendTimeoutMs,
                    errorCode = "sendTimeout",
                    message = "Request send timed out after ${request.sendTimeoutMs}ms."
                )
            }

            uploadDataSink.onReadSucceeded(false)
        }

        override fun rewind(uploadDataSink: UploadDataSink) {
            offset = 0
            uploadStarted = false
            uploadDataSink.onRewindSucceeded()
        }
    }

    private class ResponseBodyAccumulator {
        private val chunks = ArrayList<ByteArray>(4)

        var totalBytes: Long = 0L
            private set

        fun append(byteBuffer: ByteBuffer, bytesRead: Int): Boolean {
            val newTotal = totalBytes + bytesRead.toLong()
            if (newTotal > Int.MAX_VALUE) {
                return false
            }
            totalBytes = newTotal
            val chunk = ByteArray(bytesRead)
            byteBuffer.get(chunk)
            chunks.add(chunk)
            return true
        }

        fun toByteArray(): ByteArray = when (chunks.size) {
            0 -> ByteArray(0)
            1 -> chunks[0]
            else -> {
                val merged = ByteArray(totalBytes.toInt())
                var offset = 0
                for (chunk in chunks) {
                    System.arraycopy(chunk, 0, merged, offset, chunk.size)
                    offset += chunk.size
                }
                merged
            }
        }
    }

    companion object {
        private fun normalizeHeaders(info: UrlResponseInfo): Map<String?, Any?> {
            val list = info.allHeadersAsList
            val grouped = HashMap<String?, MutableList<String>>(list.size)
            for (entry in list) {
                val key = TurboResponseUtils.sanitizePigeonText(entry.key).lowercase(Locale.ROOT)
                val value = TurboResponseUtils.sanitizePigeonText(entry.value)
                grouped.getOrPut(key) { ArrayList(1) }.add(value)
            }
            return grouped
        }

        private fun extractStrictContentLength(info: UrlResponseInfo): Long? {
            val values = ArrayList<String>(1)
            for (entry in info.allHeadersAsList) {
                if (entry.key.equals("content-length", ignoreCase = true)) {
                    values.add(entry.value)
                }
            }
            return TurboResponseUtils.parseStrictContentLength(values)
        }
    }
}
