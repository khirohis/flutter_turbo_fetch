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
    private var cancelRequested = false
    private var starting = false
    private var started = false
    private var currentTimer: CronetTimerHandle? = null

    @Volatile
    private var phase: RequestPhase = RequestPhase.CONNECTING

    @Volatile
    private var lastReceiveActivityMs: Long = 0L

    private val bodyAccumulator = ResponseBodyAccumulator()
    private val maxResponseBytes: Long? = request.maxResponseBytes?.coerceAtLeast(0L)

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
                schedulePhaseTimer(
                    delayMs = request.connectTimeoutMs,
                    errorCode = "connectionTimeout",
                    message = "Connection timed out after ${request.connectTimeoutMs}ms."
                )
                true
            }
        }
        if (!shouldStart) {
            releaseResources()
            return
        }

        // Register native lifecycle before urlRequest.start() so synchronous terminal callbacks
        // can safely decrement the counter.
        onNativeStarted()

        try {
            urlRequest.start()
        } catch (t: Throwable) {
            synchronized(lifecycleLock) {
                starting = false
            }
            failAndRelease("unknown", t.message ?: "Failed to start Cronet UrlRequest.")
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

    private fun replaceTimer(delayMs: Long?, onTimeout: () -> Unit) {
        synchronized(timerLock) {
            currentTimer?.cancel()
            currentTimer = null
            if (!completed.get() && delayMs != null && delayMs > 0L) {
                currentTimer = timerScheduler.schedule(delayMs, onTimeout)
            }
        }
    }

    fun cancelTimer() {
        replaceTimer(null) {}
    }

    fun schedulePhaseTimer(delayMs: Long?, errorCode: String, message: String) {
        replaceTimer(delayMs) {
            fail(errorCode, message)
            urlRequestRef.get()?.cancel()
        }
    }

    fun startReceiveWatchdog() {
        val timeoutMs = request.receiveTimeoutMs
        if (timeoutMs == null || timeoutMs <= 0L) {
            cancelTimer()
            return
        }
        lastReceiveActivityMs = timerScheduler.nowMs()
        scheduleReceiveWatchdog(timeoutMs, timeoutMs)
    }

    private fun scheduleReceiveWatchdog(timeoutMs: Long, delayMs: Long) {
        replaceTimer(delayMs) {
            if (completed.get()) {
                return@replaceTimer
            }
            val elapsedMs = (timerScheduler.nowMs() - lastReceiveActivityMs).coerceAtLeast(0L)
            val remainingMs = timeoutMs - elapsedMs
            if (remainingMs > 0L) {
                scheduleReceiveWatchdog(timeoutMs, remainingMs)
            } else {
                fail("receiveTimeout", "Response receive timed out after ${timeoutMs}ms.")
                urlRequestRef.get()?.cancel()
            }
        }
    }

    fun cancel() {
        var reqToCancel: UrlRequest? = null
        var failImmediately = false
        synchronized(lifecycleLock) {
            cancelRequested = true
            cancelTimer()
            when {
                started -> reqToCancel = urlRequestRef.get()
                starting -> {
                    // urlRequest.start() is currently in flight and will cancel immediately upon return.
                }
                else -> failImmediately = true
            }
        }
        if (reqToCancel != null) {
            reqToCancel.cancel()
        } else if (failImmediately) {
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

    private fun abortIfCompleted(urlRequest: UrlRequest): Boolean {
        if (completed.get()) {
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
            if (abortIfCompleted(urlRequest)) {
                return
            }
            if (request.followRedirects) {
                if (!CronetRequestValidator.isAllowedHttpUrl(newLocationUrl)) {
                    failAndCancel(
                        urlRequest,
                        "connectionError",
                        "Disallowed redirect target URL."
                    )
                    return
                }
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
        }

        override fun onResponseStarted(urlRequest: UrlRequest, info: UrlResponseInfo) {
            if (abortIfCompleted(urlRequest)) {
                return
            }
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
        }

        override fun onReadCompleted(
            urlRequest: UrlRequest,
            info: UrlResponseInfo,
            byteBuffer: ByteBuffer
        ) {
            if (abortIfCompleted(urlRequest)) {
                return
            }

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
        }

        override fun onSucceeded(urlRequest: UrlRequest, info: UrlResponseInfo) {
            try {
                val bodyBytes = bodyAccumulator.toByteArray()
                val headers = normalizeHeaders(info)
                val statusMessage = TurboResponseUtils.sanitizePigeonText(info.httpStatusText)
                releaseResources()
                finish(
                    TurboHttpResponse(
                        statusCode = info.httpStatusCode.toLong(),
                        statusMessage = statusMessage,
                        headers = headers,
                        body = bodyBytes
                    )
                )
            } catch (t: Throwable) {
                failAndRelease("unknown", t.message ?: "Failed to finalize Cronet response.")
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
                phase = RequestPhase.RECEIVING
                startReceiveWatchdog()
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
