package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import okhttp3.Call
import okhttp3.Callback
import okhttp3.Headers
import okhttp3.MediaType
import okhttp3.Request
import okhttp3.RequestBody
import okhttp3.RequestBody.Companion.toRequestBody
import okhttp3.Response
import okhttp3.ResponseBody
import okhttp3.internal.http.HttpMethod
import okhttp3.internal.http2.ConnectionShutdownException
import okhttp3.internal.http2.StreamResetException
import okio.BufferedSink
import okio.BufferedSource
import java.io.EOFException
import java.io.IOException
import java.io.InterruptedIOException
import java.net.ConnectException
import java.net.NoRouteToHostException
import java.net.ProtocolException
import java.net.SocketException
import java.net.SocketTimeoutException
import java.net.UnknownHostException
import java.net.UnknownServiceException
import java.security.cert.CertificateException
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.locks.ReentrantLock
import javax.net.ssl.SSLException
import kotlin.concurrent.withLock

internal class OkHttpCallPhaseTracker {
    @Volatile
    var inConnectPhase: Boolean = false
}

internal fun createDefaultTurboHttpExecutor(): TurboHttpExecutor =
    OkHttpTurboHttpExecutor(OkHttpClientManager.shared)

/**
 * OkHttp request execution and in-flight call management layer responsible for
 * irreversible lifecycle tracking, pre-flight validation, one-shot response body buffering,
 * and error classification.
 */
internal class OkHttpTurboHttpExecutor(
    private val clientManager: OkHttpClientManager = OkHttpClientManager.shared
) : TurboHttpExecutor {
    private class TrackedCall(
        val requestId: String
    ) {
        @Volatile
        var call: Call? = null

        @Volatile
        var canceledBeforeStart: Boolean = false

        val completed = AtomicBoolean(false)
    }

    private val lifecycleLock = ReentrantLock()
    private val drainedCondition = lifecycleLock.newCondition()
    private val activeCalls = HashMap<String, MutableList<TrackedCall>>()
    private var shuttingDown: Boolean = false
    private var inFlightCompletions: Int = 0
    private val callbackThreadDepth = ThreadLocal<Int>()

    internal val activeCallCount: Int
        get() = lifecycleLock.withLock {
            activeCalls.values.sumOf { it.size }
        }

    internal fun hasActiveCall(requestId: String): Boolean = lifecycleLock.withLock {
        activeCalls[requestId]?.isNotEmpty() == true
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
        clientManager.ensureReady()
    }

    override fun shutdown() {
        val toCancel = lifecycleLock.withLock {
            shuttingDown = true
            val collected = ArrayList<TrackedCall>()
            for (entries in activeCalls.values) {
                for (entry in entries) {
                    entry.canceledBeforeStart = true
                    collected.add(entry)
                }
            }
            activeCalls.clear()
            collected
        }

        for (entry in toCancel) {
            entry.call?.cancel()
        }

        // Avoid self-deadlock when shutdown() is re-entered from inside a completion callback.
        if ((callbackThreadDepth.get() ?: 0) > 0) {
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
        if (interrupted) {
            Thread.currentThread().interrupt()
        }
    }

    override fun cancel(requestId: String) {
        if (requestId.isEmpty()) {
            return
        }
        val toCancel = lifecycleLock.withLock {
            val entries = activeCalls.remove(requestId) ?: return
            for (entry in entries) {
                entry.canceledBeforeStart = true
            }
            entries
        }
        for (entry in toCancel) {
            entry.call?.cancel()
        }
    }

    private fun removeTrackedLocked(tracked: TrackedCall) {
        val entries = activeCalls[tracked.requestId] ?: return
        val iterator = entries.iterator()
        while (iterator.hasNext()) {
            if (iterator.next() === tracked) {
                iterator.remove()
                break
            }
        }
        if (entries.isEmpty()) {
            activeCalls.remove(tracked.requestId)
        }
    }

    // -------------------------------------------------------------------------
    // Request Execution Pipeline
    // -------------------------------------------------------------------------

    override fun execute(
        request: TurboHttpRequest,
        onResult: (TurboHttpResponse) -> Unit
    ) {
        // 1. Shutdown check precedes validation, unsupported checks, and client initialization.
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

        // 2. Shared pre-flight validation.
        val validated = try {
            TurboHttpRequestValidator.validateAndNormalize(request)
        } catch (e: IllegalArgumentException) {
            onResult(
                TurboHttpResponse(
                    errorCode = "connectionError",
                    errorMessage = e.message ?: "Invalid request URL or parameters."
                )
            )
            return
        }

        // 3. Register active entry atomically before client initialization.
        val tracked = TrackedCall(request.requestId)
        val registered = lifecycleLock.withLock {
            if (shuttingDown) {
                false
            } else {
                activeCalls.getOrPut(request.requestId) { ArrayList(1) }.add(tracked)
                inFlightCompletions++
                true
            }
        }
        if (!registered) {
            onResult(
                TurboHttpResponse(
                    errorCode = "cancel",
                    errorMessage = "Executor has been shut down."
                )
            )
            return
        }

        val finishOnce: (TurboHttpResponse) -> Unit = { response ->
            if (tracked.completed.compareAndSet(false, true)) {
                lifecycleLock.withLock {
                    removeTrackedLocked(tracked)
                }
                try {
                    withReentrantShutdownGuard {
                        onResult(response)
                    }
                } finally {
                    lifecycleLock.withLock {
                        inFlightCompletions--
                        if (inFlightCompletions == 0) {
                            drainedCondition.signalAll()
                        }
                    }
                }
            }
        }

        // 4. Pre-start cancel check prevents invoking factory/session initialization after cancel.
        if (tracked.canceledBeforeStart) {
            finishOnce(
                TurboHttpResponse(
                    errorCode = "cancel",
                    errorMessage = "Request was cancelled."
                )
            )
            return
        }

        val phaseTracker = OkHttpCallPhaseTracker()
        val httpRequest = try {
            buildRequest(validated, phaseTracker)
        } catch (e: IllegalArgumentException) {
            finishOnce(
                TurboHttpResponse(
                    errorCode = "connectionError",
                    errorMessage = e.message ?: "Invalid request URL or parameters."
                )
            )
            return
        } catch (t: Throwable) {
            finishOnce(
                TurboHttpResponse(
                    errorCode = "unknown",
                    errorMessage = t.message ?: t.javaClass.simpleName
                )
            )
            return
        }

        // Re-check cancellation right before invoking the client factory / initialization hook
        // so cancellation racing during request construction never triggers factory execution.
        if (tracked.canceledBeforeStart) {
            finishOnce(
                TurboHttpResponse(
                    errorCode = "cancel",
                    errorMessage = "Request was cancelled."
                )
            )
            return
        }

        val call = try {
            val requestClient = withReentrantShutdownGuard {
                clientManager.acquireClient(request)
            }
            requestClient.newCall(httpRequest)
        } catch (t: Throwable) {
            if (tracked.canceledBeforeStart) {
                finishOnce(
                    TurboHttpResponse(
                        errorCode = "cancel",
                        errorMessage = "Request was cancelled."
                    )
                )
            } else {
                finishOnce(
                    TurboHttpResponse(
                        errorCode = "unknown",
                        errorMessage = t.message ?: t.javaClass.simpleName
                    )
                )
            }
            return
        }

        val canceledBeforeEnqueue = lifecycleLock.withLock {
            tracked.call = call
            tracked.canceledBeforeStart
        }
        if (canceledBeforeEnqueue) {
            call.cancel()
            finishOnce(
                TurboHttpResponse(
                    errorCode = "cancel",
                    errorMessage = "Request was cancelled."
                )
            )
            return
        }

        val trackingBody = httpRequest.body as? TrackingRequestBody
        try {
            call.enqueue(createCallback(validated.method, request, tracked, phaseTracker, trackingBody, finishOnce))
        } catch (t: Throwable) {
            val errorCode = if (tracked.canceledBeforeStart || call.isCanceled()) "cancel" else "unknown"
            finishOnce(
                TurboHttpResponse(
                    errorCode = errorCode,
                    errorMessage = t.message ?: t.javaClass.simpleName
                )
            )
        }
    }

    private fun buildRequest(
        validated: ValidatedHttpRequest,
        phaseTracker: OkHttpCallPhaseTracker
    ): Request {
        val headersBuilder = Headers.Builder()
        for ((key, value) in validated.headers) {
            headersBuilder.add(key, value)
        }

        val method = validated.method
        val requestBody: RequestBody? = when {
            !HttpMethod.permitsRequestBody(method) -> null
            validated.body != null && validated.body.isNotEmpty() ->
                TrackingRequestBody(validated.body.toRequestBody(null))
            HttpMethod.requiresRequestBody(method) -> ByteArray(0).toRequestBody(null)
            else -> null
        }

        return Request.Builder()
            .url(validated.url)
            .headers(headersBuilder.build())
            .method(method, requestBody)
            .tag(OkHttpCallPhaseTracker::class.java, phaseTracker)
            .build()
    }

    private fun createCallback(
        normalizedMethod: String,
        request: TurboHttpRequest,
        tracked: TrackedCall,
        phaseTracker: OkHttpCallPhaseTracker,
        trackingBody: TrackingRequestBody?,
        finishOnce: (TurboHttpResponse) -> Unit
    ): Callback = object : Callback {
        private fun buildIoErrorResponse(call: Call, e: IOException): TurboHttpResponse {
            val errorCode = classifyException(
                call = call,
                e = e,
                isSendingBody = trackingBody?.isSendingBody == true,
                inConnectPhase = phaseTracker.inConnectPhase,
                isCancelRequested = tracked.canceledBeforeStart
            )
            return TurboHttpResponse(
                errorCode = errorCode,
                errorMessage = e.message ?: e.javaClass.simpleName
            )
        }

        override fun onFailure(call: Call, e: IOException) {
            finishOnce(buildIoErrorResponse(call, e))
        }

        override fun onResponse(call: Call, response: Response) {
            if (tracked.canceledBeforeStart) {
                runCatching { response.close() }
                finishOnce(
                    TurboHttpResponse(
                        errorCode = "cancel",
                        errorMessage = "Request was cancelled."
                    )
                )
                return
            }
            val result = try {
                val built = try {
                    buildResponse(normalizedMethod, response, request.maxResponseBytes)
                } finally {
                    runCatching { response.close() }
                }
                if (built.errorCode != "maxResponseBytesExceeded" &&
                    (tracked.canceledBeforeStart || call.isCanceled())
                ) {
                    TurboHttpResponse(
                        errorCode = "cancel",
                        errorMessage = "Request was cancelled."
                    )
                } else {
                    built
                }
            } catch (e: IOException) {
                buildIoErrorResponse(call, e)
            } catch (e: Throwable) {
                val errorCode = if (tracked.canceledBeforeStart || call.isCanceled()) "cancel" else "unknown"
                TurboHttpResponse(
                    errorCode = errorCode,
                    errorMessage = e.message ?: e.javaClass.simpleName
                )
            }
            finishOnce(result)
        }
    }

    private fun buildResponse(
        requestMethod: String,
        res: Response,
        maxBytes: Long?
    ): TurboHttpResponse {
        val responseBody = res.body
        val safeMaxBytes = maxBytes?.coerceAtLeast(0L)

        // Stage 1: Content-Length pre-check (excluded for bodyless HEAD / 1xx / 204 / 304).
        val declaredContentLength = resolveStage1ContentLength(res, responseBody)
        if (safeMaxBytes != null &&
            !TurboResponseUtils.shouldSkipContentLengthPreCheck(requestMethod, res.code) &&
            declaredContentLength != null &&
            declaredContentLength > safeMaxBytes
        ) {
            return TurboHttpResponse(
                errorCode = "maxResponseBytesExceeded",
                errorMessage = TurboResponseUtils.formatMaxResponseBytesExceededMessage(
                    maxBytes = safeMaxBytes,
                    observedBytes = declaredContentLength,
                    isDeclaredContentLength = true
                )
            )
        }

        val bodyBytes: ByteArray = if (responseBody == null) {
            ByteArray(0)
        } else {
            when (val readResult = readResponseBody(responseBody, safeMaxBytes, declaredContentLength)) {
                is BodyReadResult.Success -> readResult.bytes
                is BodyReadResult.Exceeded -> return TurboHttpResponse(
                    errorCode = "maxResponseBytesExceeded",
                    errorMessage = readResult.message
                )
            }
        }

        return TurboHttpResponse(
            statusCode = res.code.toLong(),
            statusMessage = TurboResponseUtils.sanitizePigeonText(res.message),
            headers = normalizeHeaders(res.headers),
            body = bodyBytes
        )
    }

    private fun resolveStage1ContentLength(
        res: Response,
        responseBody: ResponseBody?
    ): Long? {
        val headerValues = res.headers.values("Content-Length")
        return if (headerValues.isNotEmpty()) {
            TurboResponseUtils.parseStrictContentLength(headerValues)
        } else {
            responseBody?.contentLength()?.takeIf { it >= 0L }
        }
    }

    private fun normalizeHeaders(headers: Headers): Map<String?, Any?> {
        val headerCount = headers.size
        val result = HashMap<String?, MutableList<String>>(headerCount)
        for (i in 0 until headerCount) {
            val name = TurboResponseUtils.sanitizePigeonText(headers.name(i)).lowercase(Locale.ROOT)
            val value = TurboResponseUtils.sanitizePigeonText(headers.value(i))
            result.getOrPut(name) { ArrayList(1) }.add(value)
        }
        return result
    }

    private sealed class BodyReadResult {
        class Success(val bytes: ByteArray) : BodyReadResult()
        class Exceeded(val message: String) : BodyReadResult()
    }

    private fun readResponseBody(
        responseBody: ResponseBody,
        safeMaxBytes: Long?,
        declaredContentLength: Long?
    ): BodyReadResult {
        val source = responseBody.source()
        val chunks = ArrayList<ByteArray>(4)
        var totalCount = 0L
        // Cap initial pre-allocation to MAX_READ_CHUNK_SIZE (64 KiB) to prevent OOM from spoofed Content-Length.
        var nextChunkSize = if (declaredContentLength != null &&
            declaredContentLength in 1L..MAX_READ_CHUNK_SIZE.toLong()
        ) {
            declaredContentLength.toInt()
        } else {
            INITIAL_READ_CHUNK_SIZE
        }

        while (true) {
            val remainingAllowed = if (safeMaxBytes != null) {
                val remaining = safeMaxBytes - totalCount
                if (remaining <= 0L) {
                    return if (!source.exhausted()) {
                        val extraObserved = source.buffer.size.coerceAtLeast(1L)
                        val observedBytes = totalCount + extraObserved
                        BodyReadResult.Exceeded(
                            TurboResponseUtils.formatMaxResponseBytesExceededMessage(
                                maxBytes = safeMaxBytes,
                                observedBytes = observedBytes,
                                isDeclaredContentLength = false
                            )
                        )
                    } else {
                        BodyReadResult.Success(mergeChunks(chunks, totalCount.toInt()))
                    }
                }
                remaining
            } else {
                Long.MAX_VALUE
            }

            val capacity = minOf(nextChunkSize.toLong(), remainingAllowed).toInt()
            val chunk = readChunk(source, capacity) ?: break

            totalCount += chunk.size.toLong()
            if (totalCount > Int.MAX_VALUE) {
                throw IOException("Response body exceeds maximum ByteArray size")
            }
            chunks.add(chunk)

            if (chunk.size < capacity) {
                break
            }
            nextChunkSize = if (nextChunkSize < MAX_READ_CHUNK_SIZE) {
                (nextChunkSize * 2).coerceAtMost(MAX_READ_CHUNK_SIZE)
            } else {
                MAX_READ_CHUNK_SIZE
            }
        }

        return BodyReadResult.Success(mergeChunks(chunks, totalCount.toInt()))
    }

    private fun readChunk(source: BufferedSource, capacity: Int): ByteArray? {
        if (source.exhausted()) {
            return null
        }
        val buffer = ByteArray(capacity)
        var filled = 0
        while (filled < capacity) {
            val bytesRead = source.read(buffer, filled, capacity - filled)
            if (bytesRead == -1) {
                break
            }
            filled += bytesRead
        }
        return when (filled) {
            0 -> null
            capacity -> buffer
            else -> buffer.copyOf(filled)
        }
    }

    private fun mergeChunks(chunks: List<ByteArray>, totalSize: Int): ByteArray {
        return when (chunks.size) {
            0 -> ByteArray(0)
            1 -> chunks[0]
            else -> {
                val merged = ByteArray(totalSize)
                var offset = 0
                for (chunk in chunks) {
                    System.arraycopy(chunk, 0, merged, offset, chunk.size)
                    offset += chunk.size
                }
                merged
            }
        }
    }

    // -------------------------------------------------------------------------
    // Error Classification & Tracking Helpers
    // -------------------------------------------------------------------------

    internal fun classifyException(
        call: Call,
        e: IOException,
        isSendingBody: Boolean,
        inConnectPhase: Boolean = false,
        isCancelRequested: Boolean = call.isCanceled()
    ): String {
        if (isCancelRequested) {
            return "cancel"
        }
        return when (e) {
            is SocketTimeoutException -> {
                val msg = e.message?.lowercase(Locale.ROOT) ?: ""
                when {
                    inConnectPhase || msg.contains("connect") -> "connectionTimeout"
                    isSendingBody -> "sendTimeout"
                    else -> "receiveTimeout"
                }
            }
            is InterruptedIOException -> {
                val msg = e.message?.lowercase(Locale.ROOT) ?: ""
                if (msg.contains("timeout")) {
                    when {
                        inConnectPhase -> "connectionTimeout"
                        isSendingBody -> "sendTimeout"
                        else -> "receiveTimeout"
                    }
                } else {
                    "cancel"
                }
            }
            else -> {
                if (call.isCanceled()) {
                    return "cancel"
                }
                when (e) {
                    is SSLException -> "badCertificate"
                    is UnknownHostException,
                    is ConnectException,
                    is NoRouteToHostException,
                    is SocketException,
                    is EOFException,
                    is StreamResetException,
                    is ConnectionShutdownException,
                    is ProtocolException,
                    is UnknownServiceException -> "connectionError"
                    else -> {
                        if (hasCertificateOrSslCause(e)) {
                            "badCertificate"
                        } else {
                            "unknown"
                        }
                    }
                }
            }
        }
    }

    private fun hasCertificateOrSslCause(root: Throwable): Boolean {
        var current: Throwable? = root.cause
        var depth = 0
        while (current != null && depth < MAX_CAUSE_CHAIN_DEPTH) {
            if (current is CertificateException || current is SSLException) {
                return true
            }
            val next = current.cause
            if (next === current) {
                break
            }
            current = next
            depth++
        }
        return false
    }

    /**
     * Wraps a [RequestBody] to track whether the request is currently in the body-sending phase so
     * [classifyException] can distinguish `sendTimeout` from `receiveTimeout`. If an [IOException]
     * occurs during [writeTo], [isSendingBody] remains `true`.
     */
    private class TrackingRequestBody(
        private val delegate: RequestBody
    ) : RequestBody() {
        @Volatile
        var isSendingBody: Boolean = false

        override fun contentType(): MediaType? = delegate.contentType()

        override fun contentLength(): Long = delegate.contentLength()

        override fun writeTo(sink: BufferedSink) {
            isSendingBody = true
            delegate.writeTo(sink)
            sink.flush()
            isSendingBody = false
        }
    }

    companion object {
        private const val INITIAL_READ_CHUNK_SIZE = 8 * 1024
        private const val MAX_READ_CHUNK_SIZE = 64 * 1024
        private const val MAX_CAUSE_CHAIN_DEPTH = 16
    }
}
