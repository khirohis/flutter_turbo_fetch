package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import org.chromium.net.NetworkException
import org.mockito.Mockito
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.test.AfterTest
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNotSame
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

internal class CronetTurboHttpExecutorTest {
    @AfterTest
    fun tearDown() {
        CronetClientManager.resetSharedForTesting()
    }

    private data class Harness(
        val engine: FakeCronetEngine,
        val clientManager: CronetClientManager,
        val timerScheduler: ManualTimerScheduler,
        val executor: CronetTurboHttpExecutor
    )

    private fun createHarness(
        engineFactory: (Context) -> FakeCronetEngine = { FakeCronetEngine() }
    ): Harness {
        val engine = engineFactory(Mockito.mock(Context::class.java))
        val clientManager = createTestCronetClientManager { engine }
        val timerScheduler = ManualTimerScheduler()
        val executor = CronetTurboHttpExecutor(
            clientManager = clientManager,
            callbackExecutor = DirectExecutor(),
            timerScheduler = timerScheduler
        )
        executor.ensureReady(Mockito.mock(Context::class.java))
        return Harness(engine, clientManager, timerScheduler, executor)
    }

    private fun runAndAssertOnce(
        executor: CronetTurboHttpExecutor,
        request: TurboHttpRequest,
        driver: () -> Unit = {}
    ): TurboHttpResponse {
        val callCount = AtomicInteger(0)
        val responseRef = AtomicReference<TurboHttpResponse?>()

        executor.execute(request) { response ->
            callCount.incrementAndGet()
            responseRef.set(response)
        }
        driver()

        assertEquals(1, callCount.get(), "Callback must be invoked exactly once")
        assertEquals(0, executor.activeCallCount, "activeCalls must be empty after completion")
        assertFalse(executor.hasActiveCall(request.requestId))
        return assertNotNull(responseRef.get())
    }

    @Test
    fun execute_getMultiChunkResponse_concatenatesUsingReusable64KiBDirectBufferAndNormalizesHeaders() {
        val harness = createHarness()
        val chunk1 = "hello-".encodeToByteArray()
        val chunk2 = "cronet-world".encodeToByteArray()
        val expected = chunk1 + chunk2

        val responseInfo = FakeUrlResponseInfo(
            statusCode = 201,
            statusText = "Created",
            headersList = listOf(
                "X-Custom" to "v1",
                "x-custom" to "v2",
                "Content-Type" to "text/plain"
            )
        )

        var readStep = 0
        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                req.callback.onResponseStarted(req, responseInfo)
            }
            req.onRead = { _, buffer ->
                when (readStep++) {
                    0 -> {
                        buffer.put(chunk1)
                        req.callback.onReadCompleted(req, responseInfo, buffer)
                    }
                    1 -> {
                        buffer.put(chunk2)
                        req.callback.onReadCompleted(req, responseInfo, buffer)
                    }
                    else -> {
                        req.done = true
                        req.callback.onSucceeded(req, responseInfo)
                    }
                }
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest())

        val sentReq = harness.engine.createdRequests.single()
        assertEquals(3, sentReq.readBuffers.size)
        val buffer = sentReq.readBuffers.first()
        assertTrue(buffer.isDirect, "Cronet read buffer must be a direct ByteBuffer")
        assertEquals(64 * 1024, buffer.capacity(), "Cronet read buffer must be fixed 64KiB")
        assertSame(buffer, sentReq.readBuffers[1], "Direct ByteBuffer must be reused across reads")
        assertSame(buffer, sentReq.readBuffers[2], "Direct ByteBuffer must be reused across reads")

        assertNull(response.errorCode)
        assertEquals(201L, response.statusCode)
        assertEquals("Created", response.statusMessage)
        assertContentEquals(expected, response.body)
        assertEquals(listOf("v1", "v2"), response.headers?.get("x-custom"))
        assertEquals(0, harness.timerScheduler.pendingCount)
    }

    @Test
    fun execute_emptyResponseBody_returnsEmptyByteArraySafely() {
        val harness = createHarness()
        val responseInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")

        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, responseInfo) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, responseInfo)
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest())
        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertNotNull(response.body)
        assertEquals(0, response.body.size)
    }

    @Test
    fun execute_postWithBodyAndContentType_uploadsPayloadCorrectly() {
        val harness = createHarness()
        val requestPayload = "turbo-cronet-post-payload".encodeToByteArray()
        val responseInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val uploadedRef = AtomicReference<ByteArray>()

        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                val provider = assertNotNull(req.uploadDataProvider)
                uploadedRef.set(FakeUploadDataSink(provider, chunkBufferSize = 8).readAll())
                req.callback.onResponseStarted(req, responseInfo)
            }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, responseInfo)
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                method = "POST",
                headers = mapOf("content-type" to "application/json"),
                body = requestPayload
            )
        )

        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertContentEquals(requestPayload, uploadedRef.get())
    }

    @Test
    fun execute_postWithNonEmptyBodyWithoutContentType_returnsConnectionErrorWithoutStartingRequest() {
        val harness = createHarness()

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                method = "POST",
                headers = emptyMap(),
                body = "raw-body".encodeToByteArray()
            )
        )

        assertEquals("connectionError", response.errorCode)
        assertTrue(response.errorMessage?.contains("Content-Type", ignoreCase = true) == true)
        assertEquals(0, harness.engine.createdRequests.size, "Must fail before building/starting UrlRequest")
    }

    @Test
    fun execute_postWithNullOrEmptyBodyWithoutContentType_succeedsWithoutUploadProvider() {
        val harness = createHarness()
        val responseInfo = FakeUrlResponseInfo(statusCode = 204, statusText = "No Content")

        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, responseInfo) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, responseInfo)
            }
        }

        val nullBodyResponse = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "post-null", method = "POST", body = null)
        )
        val emptyBodyResponse = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "post-empty", method = "POST", body = ByteArray(0))
        )

        assertNull(nullBodyResponse.errorCode)
        assertEquals(204L, nullBodyResponse.statusCode)
        assertNull(emptyBodyResponse.errorCode)
        assertEquals(204L, emptyBodyResponse.statusCode)
        assertTrue(harness.engine.createdRequests.all { it.uploadDataProvider == null })
    }

    @Test
    fun execute_allowBadCertificatesTrue_returnsUnknownErrorImmediatelyWithoutStartingRequest() {
        val harness = createHarness()

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(allowBadCertificates = true)
        )

        assertEquals("unknown", response.errorCode)
        assertTrue(
            response.errorMessage?.contains("Network Security Config", ignoreCase = true) == true,
            "Error message should mention Network Security Config guidance"
        )
        assertEquals(0, harness.engine.createdRequests.size)
    }

    @Test
    fun execute_whenEngineInitializationFails_returnsUnknownErrorSafely() {
        val failingManager = createTestCronetClientManager {
            throw IllegalStateException("No Cronet provider enabled")
        }
        val timerScheduler = ManualTimerScheduler()
        val executor = CronetTurboHttpExecutor(
            clientManager = failingManager,
            callbackExecutor = DirectExecutor(),
            timerScheduler = timerScheduler
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        val response = runAndAssertOnce(executor, createCronetRequest())

        assertEquals("unknown", response.errorCode)
        assertNotNull(response.errorMessage)
        assertEquals(0, timerScheduler.pendingCount)
        assertFalse(failingManager.isInitialized)
    }

    @Test
    fun execute_followRedirectsTrue_followsRedirectAndReturnsFinalResponse() {
        val harness = createHarness()
        val redirectInfo = FakeUrlResponseInfo(
            statusCode = 302,
            statusText = "Found",
            headersList = listOf("Location" to "https://example.com/final")
        )
        val finalInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val finalBody = "redirected-ok".encodeToByteArray()

        var readDone = false
        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                req.callback.onRedirectReceived(req, redirectInfo, "https://example.com/final")
            }
            req.onFollowRedirect = {
                req.callback.onResponseStarted(req, finalInfo)
            }
            req.onRead = { _, buffer ->
                if (!readDone) {
                    readDone = true
                    buffer.put(finalBody)
                    req.callback.onReadCompleted(req, finalInfo, buffer)
                } else {
                    req.done = true
                    req.callback.onSucceeded(req, finalInfo)
                }
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(followRedirects = true)
        )

        val sentReq = harness.engine.createdRequests.single()
        assertEquals(1, sentReq.followRedirectCount)
        assertEquals(0, sentReq.cancelCount)
        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertContentEquals(finalBody, response.body)
    }

    @Test
    fun execute_followRedirectsFalse_returns3xxStatusAndHeadersWithEmptyBodyAndCancelsRequest() {
        val harness = createHarness()
        val redirectInfo = FakeUrlResponseInfo(
            statusCode = 302,
            statusText = "Found",
            headersList = listOf("Location" to "https://example.com/next")
        )

        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                req.callback.onRedirectReceived(req, redirectInfo, "https://example.com/next")
            }
            req.onCancel = {
                // Simulate real Cronet firing onCanceled after cancel(); executor must not double-callback
                req.callback.onCanceled(req, redirectInfo)
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(followRedirects = false)
        )

        val sentReq = harness.engine.createdRequests.single()
        assertEquals(0, sentReq.followRedirectCount)
        assertEquals(1, sentReq.cancelCount)
        assertNull(response.errorCode)
        assertEquals(302L, response.statusCode)
        assertEquals("Found", response.statusMessage)
        assertEquals(listOf("https://example.com/next"), response.headers?.get("location"))
        assertNotNull(response.body)
        assertEquals(0, response.body.size)
        assertEquals(0, harness.timerScheduler.pendingCount)
    }

    @Test
    fun execute_maxResponseBytesExceededByContentLength_cancelsBeforeReadingAndReturnsError() {
        val harness = createHarness()
        val responseInfo = FakeUrlResponseInfo(
            statusCode = 200,
            statusText = "OK",
            headersList = listOf("Content-Length" to "100")
        )

        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, responseInfo) }
            req.onCancel = { req.callback.onCanceled(req, responseInfo) }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(maxResponseBytes = 50L)
        )

        val sentReq = harness.engine.createdRequests.single()
        assertEquals(0, sentReq.readBuffers.size, "Must cancel before invoking read() when Content-Length exceeds limit")
        assertEquals(1, sentReq.cancelCount)
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        assertNull(response.body)
    }

    @Test
    fun execute_maxResponseBytesExceededDuringChunkRead_cancelsImmediatelyWithoutTruncation() {
        val harness = createHarness()
        val responseInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val chunk1 = ByteArray(20) { 1 }
        val chunk2 = ByteArray(20) { 2 }

        var step = 0
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, responseInfo) }
            req.onRead = { _, buffer ->
                val chunk = if (step++ == 0) chunk1 else chunk2
                buffer.put(chunk)
                req.callback.onReadCompleted(req, responseInfo, buffer)
            }
            req.onCancel = { req.callback.onCanceled(req, responseInfo) }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(maxResponseBytes = 32L)
        )

        val sentReq = harness.engine.createdRequests.single()
        assertEquals(1, sentReq.cancelCount)
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        assertNull(response.body)
    }

    @Test
    fun execute_maxResponseBytesExactBoundary_succeeds() {
        val harness = createHarness()
        val payload = ByteArray(32) { 3 }
        val responseInfo = FakeUrlResponseInfo(
            statusCode = 200,
            statusText = "OK",
            headersList = listOf("Content-Length" to "32")
        )

        var readDone = false
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, responseInfo) }
            req.onRead = { _, buffer ->
                if (!readDone) {
                    readDone = true
                    buffer.put(payload)
                    req.callback.onReadCompleted(req, responseInfo, buffer)
                } else {
                    req.done = true
                    req.callback.onSucceeded(req, responseInfo)
                }
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(maxResponseBytes = 32L)
        )

        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_maxResponseBytesNull_returnsFullBody() {
        val harness = createHarness()
        val payload = "unbounded-payload".encodeToByteArray()
        val responseInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")

        var readDone = false
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, responseInfo) }
            req.onRead = { _, buffer ->
                if (!readDone) {
                    readDone = true
                    buffer.put(payload)
                    req.callback.onReadCompleted(req, responseInfo, buffer)
                } else {
                    req.done = true
                    req.callback.onSucceeded(req, responseInfo)
                }
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(maxResponseBytes = null)
        )

        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_invalidUrlOrInvalidHeaderCharacters_returnsConnectionErrorWithoutActiveRegistration() {
        val harness = createHarness()

        val badUrlResponse = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "bad-url", url = "ftp://example.com/file")
        )
        assertEquals("connectionError", badUrlResponse.errorCode)
        assertEquals(0, harness.engine.createdRequests.size)

        val malformedUrlResponse = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "malformed-url", url = "http://[::1")
        )
        assertEquals("connectionError", malformedUrlResponse.errorCode)
        assertEquals(0, harness.engine.createdRequests.size)

        val badHeaderResponse = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "bad-header",
                headers = mapOf("X-Bad\r\nName" to "value\r\ninjection")
            )
        )
        assertEquals("connectionError", badHeaderResponse.errorCode)
        assertEquals(0, harness.engine.createdRequests.size)
    }

    @Test
    fun cancel_inFlightRequest_cancelsUrlRequestAndInvokesCallbackOnceWithCancel() {
        val harness = createHarness()

        harness.engine.onBuildRequest = { req ->
            req.onCancel = {
                req.callback.onCanceled(req, null)
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "cancel-target")
        ) {
            assertTrue(harness.executor.hasActiveCall("cancel-target"))
            harness.executor.cancel("cancel-target")
        }

        assertEquals("cancel", response.errorCode)
        assertEquals(1, harness.engine.createdRequests.single().cancelCount)
        assertEquals(0, harness.timerScheduler.pendingCount)
    }

    @Test
    fun shutdown_cancelsAllInFlightRequestsWithoutShuttingDownSharedEngine() {
        val harness = createHarness()

        harness.engine.onBuildRequest = { req ->
            req.onCancel = {
                req.callback.onCanceled(req, null)
            }
        }

        val results = mutableListOf<TurboHttpResponse>()
        harness.executor.execute(createCronetRequest(requestId = "req-1")) { results.add(it) }
        harness.executor.execute(createCronetRequest(requestId = "req-2")) { results.add(it) }

        assertEquals(2, harness.executor.activeCallCount)
        assertEquals(0, harness.engine.shutdownCount)

        harness.executor.shutdown()

        assertEquals(2, results.size)
        assertTrue(results.all { it.errorCode == "cancel" })
        assertEquals(0, harness.executor.activeCallCount)
        assertTrue(harness.timerScheduler.shutdownCalled)
        assertEquals(0, harness.executor.pooledBufferCount)
        assertEquals(0, harness.engine.shutdownCount, "Shared CronetEngine must not be shut down on engine detach")

        // A subsequent executor sharing the same manager continues to reuse the live CronetEngine.
        val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, okInfo) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, okInfo)
            }
        }
        val nextExecutor = CronetTurboHttpExecutor(
            clientManager = harness.clientManager,
            callbackExecutor = DirectExecutor(),
            timerScheduler = ManualTimerScheduler()
        )
        val nextResponse = runAndAssertOnce(nextExecutor, createCronetRequest(requestId = "post-detach"))
        assertNull(nextResponse.errorCode)
        assertEquals(200L, nextResponse.statusCode)
    }

    @Test
    fun execute_phaseTimers_fireConnectSendAndReceiveTimeoutsDeterministically() {
        // 1. Connect timeout
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = { req.callback.onCanceled(req, null) }
            }
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "conn-to",
                    connectTimeoutMs = 1500L,
                    sendTimeoutMs = null,
                    receiveTimeoutMs = null
                )
            ) {
                assertEquals(1, harness.timerScheduler.pendingCount)
                assertTrue(harness.timerScheduler.fireNextActive())
            }
            assertEquals("connectionTimeout", response.errorCode)
            assertEquals(1, harness.engine.createdRequests.single().cancelCount)
        }

        // 2. Send timeout (simulated during body upload phase)
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    val provider = assertNotNull(req.uploadDataProvider)
                    // Read a partial chunk to transition into SENDING_BODY without completing upload
                    FakeUploadDataSink(provider, chunkBufferSize = 4).readOneChunk()
                }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "send-to",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "longer-body-payload".encodeToByteArray(),
                    connectTimeoutMs = 1000L,
                    sendTimeoutMs = 2000L,
                    receiveTimeoutMs = null
                )
            ) {
                // Connect timer should have been canceled when upload started; active timer is now send (2000ms)
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(2000L, active.delayMs)
                active.fire()
            }
            assertEquals("sendTimeout", response.errorCode)
        }

        // 3. Receive timeout (after response headers arrive)
        run {
            val harness = createHarness()
            val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, info) }
                req.onCancel = { req.callback.onCanceled(req, info) }
            }
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "recv-to",
                    connectTimeoutMs = 1000L,
                    sendTimeoutMs = null,
                    receiveTimeoutMs = 3000L
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(3000L, active.delayMs)
                harness.timerScheduler.advanceTimeBy(3000L)
                active.fire()
            }
            assertEquals("receiveTimeout", response.errorCode)
        }
    }

    @Test
    fun execute_receiveTimer_defersRescheduleDuringActiveReadsAndTimesOutAfterIdleDuration() {
        val harness = createHarness()
        val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val chunk1 = "part1-".encodeToByteArray()

        var step = 0
        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                req.callback.onResponseStarted(req, info)
            }
            req.onRead = { _, buffer ->
                if (step++ == 0) {
                    // Advance 1000ms before chunk1 arrives; timer must NOT be canceled/re-scheduled on read.
                    harness.timerScheduler.advanceTimeBy(1000L)
                    buffer.put(chunk1)
                    req.callback.onReadCompleted(req, info, buffer)
                }
                // Second read stalls until idle timeout fires.
            }
            req.onCancel = { req.callback.onCanceled(req, info) }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                connectTimeoutMs = null,
                sendTimeoutMs = null,
                receiveTimeoutMs = 2500L
            )
        ) {
            // Only one receive timer should exist after chunk1 was received (no per-chunk reschedule churn).
            assertEquals(1, harness.timerScheduler.handles.size)
            val initialHandle = harness.timerScheduler.activeHandles.single()
            assertEquals(2500L, initialHandle.delayMs)

            // Fire initial timer at t=2500ms (only 1500ms idle since chunk1 at t=1000ms):
            // must reschedule for the remaining 1000ms instead of timing out prematurely.
            harness.timerScheduler.advanceTimeBy(1500L)
            initialHandle.fire()
            assertEquals(2, harness.timerScheduler.handles.size)
            val rescheduledHandle = harness.timerScheduler.activeHandles.single()
            assertEquals(1000L, rescheduledHandle.delayMs)

            // Advance remaining 1000ms with no read activity -> must now time out.
            harness.timerScheduler.advanceTimeBy(1000L)
            rescheduledHandle.fire()
        }

        assertEquals("receiveTimeout", response.errorCode)
        assertEquals(0, harness.timerScheduler.pendingCount)
    }

    @Test
    fun execute_reusesPooledDirectBufferAcrossRequests_andClearsPoolOnShutdown() {
        val harness = createHarness()
        val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val payload = "pooled-buffer-test".encodeToByteArray()

        harness.engine.onBuildRequest = { req ->
            var readDone = false
            req.onStart = { req.callback.onResponseStarted(req, info) }
            req.onRead = { _, buffer ->
                if (!readDone) {
                    readDone = true
                    buffer.put(payload)
                    req.callback.onReadCompleted(req, info, buffer)
                } else {
                    req.done = true
                    req.callback.onSucceeded(req, info)
                }
            }
        }

        runAndAssertOnce(harness.executor, createCronetRequest(requestId = "pool-1"))
        val firstBuffer = harness.engine.createdRequests[0].readBuffers.first()
        assertEquals(1, harness.executor.pooledBufferCount)

        runAndAssertOnce(harness.executor, createCronetRequest(requestId = "pool-2"))
        val secondBuffer = harness.engine.createdRequests[1].readBuffers.first()
        assertSame(firstBuffer, secondBuffer, "Direct ByteBuffer should be reused from bounded pool")
        assertEquals(1, harness.executor.pooledBufferCount)

        harness.executor.shutdown()
        assertEquals(0, harness.executor.pooledBufferCount)

        // Irreversible executor contract: shutdown executor rejects new requests with cancel and allocates no buffer.
        val afterShutdown = runAndAssertOnce(harness.executor, createCronetRequest(requestId = "pool-3-after-shutdown"))
        assertEquals("cancel", afterShutdown.errorCode)
        assertEquals(0, harness.executor.pooledBufferCount)

        // A fresh executor (created on re-attach) allocates a new buffer and continues sharing the live engine.
        val freshExecutor = CronetTurboHttpExecutor(
            clientManager = harness.clientManager,
            callbackExecutor = DirectExecutor(),
            timerScheduler = ManualTimerScheduler()
        )
        runAndAssertOnce(freshExecutor, createCronetRequest(requestId = "pool-3"))
        val thirdBuffer = harness.engine.createdRequests[2].readBuffers.first()
        assertNotSame(firstBuffer, thirdBuffer, "Pool must be cleared on shutdown and allocate fresh buffer on recovery")
    }

    @Test
    fun execute_knownAndUnknownLargeMultiChunkBodies_concatenateAccurately() {
        val harness = createHarness()
        val knownPayload = ByteArray(100 * 1024) { index -> ((index * 13) and 0xFF).toByte() }
        val unknownPayload = ByteArray(150 * 1024) { index -> ((index * 29) and 0xFF).toByte() }

        fun configureStream(payload: ByteArray, includeContentLength: Boolean) {
            val headers = if (includeContentLength) {
                listOf("Content-Length" to payload.size.toString())
            } else {
                emptyList()
            }
            val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK", headersList = headers)
            harness.engine.onBuildRequest = { req ->
                var offset = 0
                req.onStart = { req.callback.onResponseStarted(req, info) }
                req.onRead = { _, buffer ->
                    if (offset < payload.size) {
                        val toCopy = minOf(buffer.remaining(), payload.size - offset, 24 * 1024)
                        buffer.put(payload, offset, toCopy)
                        offset += toCopy
                        req.callback.onReadCompleted(req, info, buffer)
                    } else {
                        req.done = true
                        req.callback.onSucceeded(req, info)
                    }
                }
            }
        }

        configureStream(knownPayload, includeContentLength = true)
        val knownRes = runAndAssertOnce(harness.executor, createCronetRequest(requestId = "large-known"))
        assertNull(knownRes.errorCode)
        assertContentEquals(knownPayload, knownRes.body)

        configureStream(unknownPayload, includeContentLength = false)
        val unknownRes = runAndAssertOnce(harness.executor, createCronetRequest(requestId = "large-unknown"))
        assertNull(unknownRes.errorCode)
        assertContentEquals(unknownPayload, unknownRes.body)
    }

    @Test
    fun execute_hugeSpoofedContentLengthWithEmptyStream_doesNotOomAndReturnsEmptyBody() {
        val harness = createHarness()
        val info = FakeUrlResponseInfo(
            statusCode = 200,
            statusText = "OK",
            headersList = listOf("Content-Length" to (512L * 1024L * 1024L).toString())
        )
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, info) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, info)
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest(maxResponseBytes = null))
        assertNull(response.errorCode)
        assertNotNull(response.body)
        assertEquals(0, response.body.size)
    }

    @Test
    fun execute_uninitializedEngine_initializesAsynchronouslyAndSupportsEarlyCancel() {
        var factoryCalls = 0
        val fakeEngine = FakeCronetEngine()
        val clientManager = createTestCronetClientManager {
            factoryCalls++
            fakeEngine
        }
        val deferredExecutor = DeferredExecutor()
        val timerScheduler = ManualTimerScheduler()
        val executor = CronetTurboHttpExecutor(
            clientManager = clientManager,
            callbackExecutor = deferredExecutor,
            timerScheduler = timerScheduler
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        // 1. Cancel before background engine init runs: must complete with cancel without creating engine.
        val canceledResponseRef = AtomicReference<TurboHttpResponse?>()
        val cancelCallCount = AtomicInteger(0)
        executor.execute(createCronetRequest(requestId = "early-cancel")) { response ->
            cancelCallCount.incrementAndGet()
            canceledResponseRef.set(response)
        }
        assertEquals(0, factoryCalls, "Engine must not be initialized synchronously on caller thread")
        assertTrue(executor.hasActiveCall("early-cancel"))

        executor.cancel("early-cancel")
        deferredExecutor.runAll()

        assertEquals(0, factoryCalls, "Canceled request must not initialize CronetEngine")
        assertEquals(1, cancelCallCount.get())
        assertEquals("cancel", canceledResponseRef.get()?.errorCode)
        assertEquals(0, executor.activeCallCount)

        // 2. Normal request initializes engine on background executor and completes.
        val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        fakeEngine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, info) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, info)
            }
        }
        val okResponseRef = AtomicReference<TurboHttpResponse?>()
        executor.execute(createCronetRequest(requestId = "async-init")) { okResponseRef.set(it) }
        assertEquals(0, factoryCalls, "Engine initialization must be deferred to background executor")

        deferredExecutor.runAll()
        assertEquals(1, factoryCalls)
        assertNull(okResponseRef.get()?.errorCode)
        assertEquals(200L, okResponseRef.get()?.statusCode)
        assertEquals(0, executor.activeCallCount)
    }

    @Test
    fun shutdown_withOwnedCallbackExecutorAndInFlightRequest_deliversOnCanceledWithoutRejection() {
        val fakeEngine = FakeCronetEngine()
        val requestStarted = CountDownLatch(1)
        val resultLatch = CountDownLatch(1)
        val resultRef = AtomicReference<TurboHttpResponse?>()

        fakeEngine.onBuildRequest = { req ->
            req.onStart = { requestStarted.countDown() }
            req.onCancel = {
                // Simulate Cronet native thread posting onCanceled to callbackExecutor asynchronously
                // even after executor.shutdown() has been invoked.
                req.callbackExecutor.execute {
                    req.callback.onCanceled(req, null)
                }
            }
        }

        val clientManager = createTestCronetClientManager { fakeEngine }
        val executor = CronetTurboHttpExecutor(
            clientManager = clientManager,
            timerScheduler = ManualTimerScheduler()
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        executor.execute(createCronetRequest(requestId = "owned-shutdown")) { response ->
            resultRef.set(response)
            resultLatch.countDown()
        }

        assertTrue(requestStarted.await(5, TimeUnit.SECONDS))
        executor.shutdown()

        assertTrue(resultLatch.await(5, TimeUnit.SECONDS), "onCanceled must complete without RejectedExecutionException")
        assertEquals("cancel", resultRef.get()?.errorCode)
        assertEquals(0, fakeEngine.shutdownCount)
    }

    @Test
    fun execute_nonNetworkCronetException_returnsUnknownError() {
        val harness = createHarness()
        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                req.callback.onFailed(req, null, FakeCronetException("Internal Cronet failure"))
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest())
        assertEquals("unknown", response.errorCode)
        assertEquals("Internal Cronet failure", response.errorMessage)
    }

    @Test
    fun classifyNetworkException_mapsTimeoutsCertificatesConnectionAndUnknownErrorsCorrectly() {
        val harness = createHarness()
        val executor = harness.executor

        // Connect timeout code
        assertEquals(
            "connectionTimeout",
            executor.classifyNetworkException(
                FakeNetworkException("Connect timed out", NetworkException.ERROR_CONNECTION_TIMED_OUT),
                RequestPhase.CONNECTING
            )
        )

        // General timed out code maps by active phase
        assertEquals(
            "connectionTimeout",
            executor.classifyNetworkException(
                FakeNetworkException("Timed out", NetworkException.ERROR_TIMED_OUT),
                RequestPhase.CONNECTING
            )
        )
        assertEquals(
            "sendTimeout",
            executor.classifyNetworkException(
                FakeNetworkException("Timed out", NetworkException.ERROR_TIMED_OUT),
                RequestPhase.SENDING_BODY
            )
        )
        assertEquals(
            "receiveTimeout",
            executor.classifyNetworkException(
                FakeNetworkException("Timed out", NetworkException.ERROR_TIMED_OUT),
                RequestPhase.RECEIVING
            )
        )

        // Certificate errors (-200..-299) and SSL handshake internal error codes
        for (internalCode in listOf(-200, -202, -299, -107, -113, -136, -150, -167)) {
            assertEquals(
                "badCertificate",
                executor.classifyNetworkException(
                    FakeNetworkException("Cert/TLS error", NetworkException.ERROR_OTHER, internalCode),
                    RequestPhase.CONNECTING
                )
            )
        }

        // Standard network / connection errors
        for (code in listOf(
            NetworkException.ERROR_HOSTNAME_NOT_RESOLVED,
            NetworkException.ERROR_INTERNET_DISCONNECTED,
            NetworkException.ERROR_NETWORK_CHANGED,
            NetworkException.ERROR_CONNECTION_CLOSED,
            NetworkException.ERROR_CONNECTION_REFUSED,
            NetworkException.ERROR_CONNECTION_RESET,
            NetworkException.ERROR_ADDRESS_UNREACHABLE,
            NetworkException.ERROR_QUIC_PROTOCOL_FAILED
        )) {
            assertEquals(
                "connectionError",
                executor.classifyNetworkException(
                    FakeNetworkException("Network error", code),
                    RequestPhase.CONNECTING
                )
            )
        }

        // Non-certificate ERROR_OTHER falls back to connectionError
        assertEquals(
            "connectionError",
            executor.classifyNetworkException(
                FakeNetworkException("Other network failure", NetworkException.ERROR_OTHER, -105),
                RequestPhase.RECEIVING
            )
        )
    }

    @Test
    fun execute_followRedirectsTrue_rejectsNonHttpRedirectSchemeWithConnectionError() {
        for (disallowedTarget in listOf(
            "file:///etc/passwd",
            "javascript:alert(1)",
            "http://",
            "https://user:secretpass@example.com/next",
            "https://secretuser@example.com/next"
        )) {
            val harness = createHarness()
            val redirectInfo = FakeUrlResponseInfo(
                statusCode = 302,
                statusText = "Found",
                headersList = listOf("Location" to disallowedTarget)
            )
            var followCalled = false
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    req.callback.onRedirectReceived(req, redirectInfo, disallowedTarget)
                }
                req.onFollowRedirect = {
                    followCalled = true
                }
                req.onCancel = {
                    req.callback.onCanceled(req, null)
                }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "bad-redirect-$disallowedTarget", followRedirects = true)
            )
            assertEquals("connectionError", response.errorCode, "Expected connectionError for $disallowedTarget")
            assertFalse(
                response.errorMessage?.contains("secretpass") == true ||
                    response.errorMessage?.contains("secretuser") == true,
                "Redirect error message must not leak userinfo credentials"
            )
            assertFalse(followCalled, "Must fail closed without calling followRedirect() for $disallowedTarget")
            assertEquals(1, harness.engine.createdRequests.single().cancelCount)
        }
    }

    @Test
    fun execute_invalidMethodCharacters_returnsConnectionErrorWithoutStartingRequest() {
        val harness = createHarness()
        for (badMethod in listOf("GET\r\n", "G ET", "POST:BAD")) {
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "bad-method-$badMethod", method = badMethod)
            )
            assertEquals("connectionError", response.errorCode, "Expected connectionError for method '$badMethod'")
        }
        assertEquals(0, harness.engine.createdRequests.size)
    }

    @Test
    fun execute_exceptionDuringOnSucceeded_returnsUnknownErrorAndReleasesBuffer() {
        val harness = createHarness()
        val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val failingInfo = Mockito.mock(org.chromium.net.UrlResponseInfo::class.java)
        Mockito.`when`(failingInfo.allHeadersAsList).thenThrow(RuntimeException("Corrupted Cronet headers"))

        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, okInfo) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, failingInfo)
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest(requestId = "succeed-throw"))
        assertEquals("unknown", response.errorCode)
        assertEquals("Corrupted Cronet headers", response.errorMessage)
        assertEquals(1, harness.executor.pooledBufferCount, "DirectByteBuffer must be returned to pool on failure")
    }

    // -------------------------------------------------------------------------
    // Phase A (M1): Shutdown, Duplicate requestId, Pre-flight Order & Reentrancy
    // -------------------------------------------------------------------------

    @Test
    fun shutdown_makesExecutorIrreversible_andReturnsCancelBeforeValidationAndUnsupportedCheck() {
        val factoryCalls = AtomicInteger(0)
        val clientManager = createTestCronetClientManager {
            factoryCalls.incrementAndGet()
            FakeCronetEngine()
        }
        val executor = CronetTurboHttpExecutor(
            clientManager = clientManager,
            callbackExecutor = DirectExecutor(),
            timerScheduler = ManualTimerScheduler()
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        executor.shutdown()
        executor.shutdown()

        for (request in listOf(
            createCronetRequest(requestId = "", url = "ftp://invalid", allowBadCertificates = true),
            createCronetRequest(requestId = "after-shutdown-badcert", allowBadCertificates = true),
            createCronetRequest(requestId = "after-shutdown-invalid", url = "https://user:pass@example.com/"),
            createCronetRequest(requestId = "after-shutdown-valid")
        )) {
            val response = runAndAssertOnce(executor, request)
            assertEquals("cancel", response.errorCode, "Shutdown executor must return cancel first")
            assertNull(response.body)
        }
        assertEquals(0, factoryCalls.get(), "Engine factory must never be called after shutdown")
    }

    @Test
    fun execute_preFlightEvaluationOrder_validatesBeforeAllowBadCertificatesUnsupportedCheck() {
        val harness = createHarness()

        val badUrlWithBadCert = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "order-bad-url",
                url = "ftp://example.com/file",
                allowBadCertificates = true
            )
        )
        assertEquals(
            "connectionError",
            badUrlWithBadCert.errorCode,
            "Pre-flight validation must run before engine unsupported-feature check"
        )

        val emptyIdWithBadCert = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "",
                allowBadCertificates = true
            )
        )
        assertEquals("connectionError", emptyIdWithBadCert.errorCode)
        assertEquals(0, harness.engine.createdRequests.size)
    }

    @Test
    fun execute_duplicateRequestIds_cancelAndShutdownAffectAllEntriesWithoutOrphaning() {
        // 1. cancel(id) cancels both entries sharing the same requestId.
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = { req.callback.onCanceled(req, null) }
            }
            val results = mutableListOf<TurboHttpResponse>()
            harness.executor.execute(createCronetRequest(requestId = "dup-cancel")) { results.add(it) }
            harness.executor.execute(createCronetRequest(requestId = "dup-cancel")) { results.add(it) }

            assertEquals(2, harness.executor.activeCallCount)
            harness.executor.cancel("dup-cancel")

            assertEquals(2, results.size)
            assertTrue(results.all { it.errorCode == "cancel" })
            assertEquals(0, harness.executor.activeCallCount)
            assertFalse(harness.executor.hasActiveCall("dup-cancel"))
        }

        // 2. First duplicate entry completing must not remove the second entry.
        run {
            val harness = createHarness()
            val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
            val created = mutableListOf<FakeUrlRequest>()
            harness.engine.onBuildRequest = { req ->
                created.add(req)
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val firstResponse = AtomicReference<TurboHttpResponse?>()
            val secondResponse = AtomicReference<TurboHttpResponse?>()
            harness.executor.execute(createCronetRequest(requestId = "dup-partial")) { firstResponse.set(it) }
            harness.executor.execute(createCronetRequest(requestId = "dup-partial")) { secondResponse.set(it) }
            assertEquals(2, harness.executor.activeCallCount)

            // Finish first request normally
            created[0].callback.onResponseStarted(created[0], okInfo)
            created[0].callback.onSucceeded(created[0], okInfo)
            assertNull(firstResponse.get()?.errorCode)
            assertEquals(200L, firstResponse.get()?.statusCode)
            assertEquals(1, harness.executor.activeCallCount)
            assertTrue(harness.executor.hasActiveCall("dup-partial"))

            // Cancel remaining second entry
            harness.executor.cancel("dup-partial")
            assertEquals("cancel", secondResponse.get()?.errorCode)
            assertEquals(0, harness.executor.activeCallCount)
        }

        // 3. shutdown() cancels all duplicate entries.
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = { req.callback.onCanceled(req, null) }
            }
            val results = mutableListOf<TurboHttpResponse>()
            harness.executor.execute(createCronetRequest(requestId = "dup-shutdown")) { results.add(it) }
            harness.executor.execute(createCronetRequest(requestId = "dup-shutdown")) { results.add(it) }

            harness.executor.shutdown()
            assertEquals(2, results.size)
            assertTrue(results.all { it.errorCode == "cancel" })
            assertEquals(0, harness.executor.activeCallCount)
        }
    }

    @Test
    fun cancel_emptyRequestId_isNoOpAndDoesNotAffectInFlightRequests() {
        val harness = createHarness()
        val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        var reqRef: FakeUrlRequest? = null
        harness.engine.onBuildRequest = { req ->
            reqRef = req
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, info)
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest(requestId = "keep-alive")) {
            harness.executor.cancel("")
            assertTrue(harness.executor.hasActiveCall("keep-alive"))
            val req = assertNotNull(reqRef)
            req.callback.onResponseStarted(req, info)
        }

        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
    }

    @Test
    fun shutdown_concurrentCallsWaitForInFlightCompletion_andCallbackReentrantShutdownDoesNotDeadlock() {
        val fakeEngine = FakeCronetEngine()
        val requestStarted = CountDownLatch(1)
        val allowOnCanceled = CountDownLatch(1)
        val callbackCompleted = AtomicBoolean(false)

        fakeEngine.onBuildRequest = { req ->
            req.onStart = { requestStarted.countDown() }
            req.onCancel = {
                req.callbackExecutor.execute {
                    allowOnCanceled.await(5, TimeUnit.SECONDS)
                    req.callback.onCanceled(req, null)
                }
            }
        }

        val executor = CronetTurboHttpExecutor(
            clientManager = createTestCronetClientManager { fakeEngine },
            timerScheduler = ManualTimerScheduler()
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        val callbackLatch = CountDownLatch(1)
        val responseRef = AtomicReference<TurboHttpResponse?>()
        executor.execute(createCronetRequest(requestId = "reentrant-cronet")) { response ->
            responseRef.set(response)
            // Reentrant shutdown from inside completion callback must not deadlock
            executor.shutdown()
            callbackCompleted.set(true)
            callbackLatch.countDown()
        }

        assertTrue(requestStarted.await(5, TimeUnit.SECONDS))

        val pool = Executors.newFixedThreadPool(2)
        val shutdownReturned = CountDownLatch(2)
        val bothSawCompleted = AtomicBoolean(true)
        try {
            repeat(2) {
                pool.execute {
                    try {
                        executor.shutdown()
                        if (!callbackCompleted.get()) {
                            bothSawCompleted.set(false)
                        }
                    } finally {
                        shutdownReturned.countDown()
                    }
                }
            }
            allowOnCanceled.countDown()
            assertTrue(callbackLatch.await(5, TimeUnit.SECONDS), "Reentrant shutdown inside callback must not deadlock")
            assertTrue(shutdownReturned.await(5, TimeUnit.SECONDS), "Concurrent shutdown calls must all return")
            assertTrue(bothSawCompleted.get(), "Concurrent shutdown callers must wait until in-flight callbacks drain")
            assertEquals("cancel", responseRef.get()?.errorCode)
        } finally {
            pool.shutdownNow()
        }
    }

    // -------------------------------------------------------------------------
    // Phase A (M2): maxResponseBytes Boundary Cases
    // -------------------------------------------------------------------------

    @Test
    fun execute_maxResponseBytesNegativeAndZero_allowEmptyBodyAndRejectNonEmptyWithObservedValues() {
        for (limit in listOf(-1L, 0L)) {
            // Empty body succeeds
            val emptyHarness = createHarness()
            val emptyInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
            emptyHarness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, emptyInfo) }
                req.onRead = { _, _ ->
                    req.done = true
                    req.callback.onSucceeded(req, emptyInfo)
                }
            }
            val emptyRes = runAndAssertOnce(
                emptyHarness.executor,
                createCronetRequest(requestId = "empty-$limit", maxResponseBytes = limit)
            )
            assertNull(emptyRes.errorCode)
            assertEquals(0, emptyRes.body?.size)

            // 1-byte body fails with limit (0) and observed size (1)
            val overHarness = createHarness()
            val overInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
            overHarness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, overInfo) }
                req.onRead = { _, buffer ->
                    buffer.put(0x41.toByte())
                    req.callback.onReadCompleted(req, overInfo, buffer)
                }
                req.onCancel = { req.callback.onCanceled(req, overInfo) }
            }
            val overRes = runAndAssertOnce(
                overHarness.executor,
                createCronetRequest(requestId = "one-$limit", maxResponseBytes = limit)
            )
            assertEquals("maxResponseBytesExceeded", overRes.errorCode)
            val msg = assertNotNull(overRes.errorMessage)
            assertTrue(msg.contains("0"), "Error message must include normalized limit 0: $msg")
            assertTrue(msg.contains("1"), "Error message must include observed bytes 1: $msg")
        }
    }

    @Test
    fun execute_maxResponseBytes_excludesHead1xx204And304FromStage1ContentLengthCheck() {
        val cases = listOf(
            Triple("HEAD", 200, "OK"),
            Triple("GET", 103, "Early Hints"),
            Triple("GET", 204, "No Content"),
            Triple("GET", 304, "Not Modified")
        )
        for ((method, statusCode, statusText) in cases) {
            val harness = createHarness()
            val info = FakeUrlResponseInfo(
                statusCode = statusCode,
                statusText = statusText,
                headersList = listOf("Content-Length" to "1000")
            )
            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, info) }
                req.onRead = { _, _ ->
                    req.done = true
                    req.callback.onSucceeded(req, info)
                }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "exclude-$method-$statusCode",
                    method = method,
                    maxResponseBytes = 10L
                )
            )
            assertNull(response.errorCode, "Stage 1 must exclude $method $statusCode")
            assertEquals(statusCode.toLong(), response.statusCode)
            assertEquals(0, response.body?.size)
        }
    }

    @Test
    fun execute_maxResponseBytes_excludesRedirectIntermediateResponseAndEnforcesFinal3xxWithoutLocation() {
        // 1. Intermediate 302 with oversized Content-Length, final 200 within limit -> succeeds
        run {
            val harness = createHarness()
            val redirectInfo = FakeUrlResponseInfo(
                statusCode = 302,
                statusText = "Found",
                headersList = listOf("Location" to "https://example.com/final", "Content-Length" to "1000")
            )
            val finalInfo = FakeUrlResponseInfo(
                statusCode = 200,
                statusText = "OK",
                headersList = listOf("Content-Length" to "2")
            )
            var sent = false
            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onRedirectReceived(req, redirectInfo, "https://example.com/final") }
                req.onFollowRedirect = { req.callback.onResponseStarted(req, finalInfo) }
                req.onRead = { _, buffer ->
                    if (!sent) {
                        sent = true
                        buffer.put("ok".encodeToByteArray())
                        req.callback.onReadCompleted(req, finalInfo, buffer)
                    } else {
                        req.done = true
                        req.callback.onSucceeded(req, finalInfo)
                    }
                }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "redir-intermediate", followRedirects = true, maxResponseBytes = 10L)
            )
            assertNull(response.errorCode)
            assertEquals("ok", response.body?.decodeToString())
        }

        // 2. Final 3xx without Location and oversized Content-Length -> Stage 1 rejects
        run {
            val harness = createHarness()
            val final3xx = FakeUrlResponseInfo(
                statusCode = 302,
                statusText = "Found",
                headersList = listOf("Content-Length" to "100")
            )
            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, final3xx) }
                req.onCancel = { req.callback.onCanceled(req, final3xx) }
            }
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "final-3xx", followRedirects = true, maxResponseBytes = 10L)
            )
            assertEquals("maxResponseBytesExceeded", response.errorCode)
            val msg = assertNotNull(response.errorMessage)
            assertTrue(msg.contains("10"))
            assertTrue(msg.contains("100"))
        }
    }

    @Test
    fun execute_maxResponseBytes_conflictingOrInvalidContentLengthFallsBackToStage2AndCompressedEnforcesStage1() {
        val invalidHeaderCases: List<Pair<String, List<Pair<String, String>>>> = listOf(
            "conflicting" to listOf("Content-Length" to "10", "Content-Length" to "100"),
            "non-numeric" to listOf("Content-Length" to "abc"),
            "negative" to listOf("Content-Length" to "-5"),
            "comma-separated" to listOf("Content-Length" to "100, 100"),
            "overflow" to listOf("Content-Length" to "99999999999999999999999999999")
        )

        for ((label, headers) in invalidHeaderCases) {
            // Within limit -> succeeds
            val okHarness = createHarness()
            val okPayload = ByteArray(4) { 1 }
            val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK", headersList = headers)
            var okRead = false
            okHarness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, okInfo) }
                req.onRead = { _, buffer ->
                    if (!okRead) {
                        okRead = true
                        buffer.put(okPayload)
                        req.callback.onReadCompleted(req, okInfo, buffer)
                    } else {
                        req.done = true
                        req.callback.onSucceeded(req, okInfo)
                    }
                }
            }
            val okRes = runAndAssertOnce(
                okHarness.executor,
                createCronetRequest(requestId = "cl-ok-$label", maxResponseBytes = 5L)
            )
            assertNull(okRes.errorCode, "Stage 1 must skip invalid/conflicting Content-Length ($label)")
            assertContentEquals(okPayload, okRes.body)

            // Over limit -> Stage 2 rejects with limit and observed bytes
            val overHarness = createHarness()
            val overPayload = ByteArray(12) { 2 }
            val overInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK", headersList = headers)
            overHarness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, overInfo) }
                req.onRead = { _, buffer ->
                    buffer.put(overPayload)
                    req.callback.onReadCompleted(req, overInfo, buffer)
                }
                req.onCancel = { req.callback.onCanceled(req, overInfo) }
            }
            val overRes = runAndAssertOnce(
                overHarness.executor,
                createCronetRequest(requestId = "cl-over-$label", maxResponseBytes = 5L)
            )
            assertEquals("maxResponseBytesExceeded", overRes.errorCode)
            val msg = assertNotNull(overRes.errorMessage)
            assertTrue(msg.contains("5"), "Stage 2 message must include limit ($label): $msg")
            assertTrue(msg.contains("12"), "Stage 2 message must include observed bytes ($label): $msg")
        }

        // Duplicate identical Content-Length -> Stage 1 rejects before read()
        run {
            val harness = createHarness()
            val info = FakeUrlResponseInfo(
                statusCode = 200,
                statusText = "OK",
                headersList = listOf("Content-Length" to "100", "Content-Length" to "100")
            )
            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, info) }
                req.onCancel = { req.callback.onCanceled(req, info) }
            }
            val res = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "cl-dup-same", maxResponseBytes = 50L)
            )
            assertEquals("maxResponseBytesExceeded", res.errorCode)
            assertEquals(0, harness.engine.createdRequests.single().readBuffers.size)
        }

        // Retained Content-Encoding + Content-Length -> Stage 1 still enforces declared Content-Length (Policy 5-A)
        run {
            val harness = createHarness()
            val info = FakeUrlResponseInfo(
                statusCode = 200,
                statusText = "OK",
                headersList = listOf("Content-Encoding" to "gzip", "Content-Length" to "100")
            )
            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, info) }
                req.onCancel = { req.callback.onCanceled(req, info) }
            }
            val res = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "cl-compressed", maxResponseBytes = 50L)
            )
            assertEquals("maxResponseBytesExceeded", res.errorCode)
            assertEquals(0, harness.engine.createdRequests.single().readBuffers.size)
        }
    }

    // -------------------------------------------------------------------------
    // Phase A (M3): Shared Pre-flight Validation Test Vectors
    // -------------------------------------------------------------------------

    @Test
    fun execute_preFlightValidation_rejectsAllCommonInvalidVectorsWithoutStartingRequest() {
        val harness = createHarness()

        fun assertRejected(label: String, request: TurboHttpRequest, forbiddenSubstrings: List<String> = emptyList()) {
            val response = runAndAssertOnce(harness.executor, request)
            assertEquals("connectionError", response.errorCode, "Expected connectionError for $label")
            val msg = assertNotNull(response.errorMessage, "Expected error message for $label")
            for (secret in forbiddenSubstrings) {
                assertFalse(msg.contains(secret), "Error message must not leak '$secret' for $label: $msg")
            }
        }

        // Empty requestId
        assertRejected("empty requestId", createCronetRequest(requestId = ""))

        // Invalid HTTP methods (no trim, strict RFC 9110 tchar)
        for (badMethod in listOf("", " GET", "GET ", "G T", "GET\r\n", "G:T", "G(T)", "GÉ")) {
            assertRejected("method '$badMethod'", createCronetRequest(requestId = "bad-method", method = badMethod))
        }

        // Disallowed URL schemes
        for (badScheme in listOf("", "ftp://example.com", "file:///etc/passwd", "ws://example.com", "wss://example.com")) {
            assertRejected("scheme '$badScheme'", createCronetRequest(requestId = "bad-scheme", url = badScheme))
        }

        // Malformed URL structure / host / port / whitespace / control chars / alternative IPv4 forms
        for (badUrl in listOf(
            "https://",
            "https:///path",
            "https://example.com:/",
            "https://example.com:0/",
            "https://example.com:65536/",
            "https://999.999.999.999/",
            "https://127.1/",
            "https://2130706433/",
            "https://0177.0.0.1/",
            "https://0x7f.0.0.1/",
            "https://127.0.0.01/",
            "https://[not-ipv6]/",
            "https://ex ample.com/",
            "https://example.com/\r\n"
        )) {
            assertRejected("url '$badUrl'", createCronetRequest(requestId = "bad-url", url = badUrl))
        }

        // URL userinfo must be rejected without leaking credentials
        assertRejected(
            "userinfo user:pass",
            createCronetRequest(requestId = "userinfo-1", url = "https://user:secretpass@example.com/"),
            forbiddenSubstrings = listOf("user", "secretpass")
        )
        assertRejected(
            "userinfo user",
            createCronetRequest(requestId = "userinfo-2", url = "https://secretuser@example.com/"),
            forbiddenSubstrings = listOf("secretuser")
        )

        // Invalid header names (strict tchar)
        for (badHeaderName in listOf("", "X Foo", "X:Foo", ":path", "X(Foo)", "X\r\n", "X-日本語")) {
            assertRejected(
                "header name '$badHeaderName'",
                createCronetRequest(requestId = "bad-hname", headers = mapOf(badHeaderName to "ok"))
            )
        }

        // Invalid header values (printable ASCII + HTAB only)
        for (badHeaderValue in listOf("a\r\nb", "a\nb", "a\u0000b", "a\u0001b", "a\u007fb", "日本語")) {
            assertRejected(
                "header value '$badHeaderValue'",
                createCronetRequest(requestId = "bad-hval", headers = mapOf("X-Test" to badHeaderValue))
            )
        }

        // Non-empty body for GET / HEAD (both with and without Content-Type)
        assertRejected(
            "GET with non-empty body and Content-Type",
            createCronetRequest(
                requestId = "get-body-ct",
                method = "GET",
                headers = mapOf("Content-Type" to "text/plain"),
                body = byteArrayOf(1)
            )
        )
        assertRejected(
            "HEAD with non-empty body and Content-Type",
            createCronetRequest(
                requestId = "head-body-ct",
                method = "HEAD",
                headers = mapOf("Content-Type" to "text/plain"),
                body = byteArrayOf(1)
            )
        )

        assertEquals(0, harness.engine.createdRequests.size, "Pre-flight failures must never build UrlRequest")
    }

    @Test
    fun execute_preFlightValidation_acceptsValidVectorsNormalizesMethodStripsFragmentAndPreservesEmptyHeaders() {
        val harness = createHarness()
        val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, okInfo) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, okInfo)
            }
        }

        // Lowercase method + fragment stripping + empty & HTAB header values + null entries skipped + empty GET body
        val res1 = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "valid-1",
                url = "https://example.com/a?b=1#sec",
                method = "get",
                headers = mapOf(
                    "X-Empty" to "",
                    "X-Tab" to "a\tb",
                    null to "ignored",
                    "X-Null-Val" to null
                ),
                body = ByteArray(0)
            )
        )
        assertNull(res1.errorCode)
        val req1 = harness.engine.createdRequests[0]
        assertEquals("GET", req1.httpMethod)
        assertEquals("https://example.com/a?b=1", req1.url)
        assertTrue(req1.headers.contains("X-Empty" to ""))
        assertTrue(req1.headers.contains("X-Tab" to "a\tb"))
        assertFalse(req1.headers.any { it.first == "X-Null-Val" })

        // Custom tchar method + @ in path/query (not userinfo)
        val res2 = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "valid-2",
                url = "https://example.com/users/@alice?email=a@b.com",
                method = "CUSTOM-METHOD_1",
                body = null
            )
        )
        assertNull(res2.errorCode)
        assertEquals("CUSTOM-METHOD_1", harness.engine.createdRequests[1].httpMethod)

        // Normal IPv6 + HEAD with empty body
        val res3 = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "valid-3",
                url = "https://[::1]:8443/path",
                method = "HEAD",
                body = ByteArray(0)
            )
        )
        assertNull(res3.errorCode)
        assertEquals("HEAD", harness.engine.createdRequests[2].httpMethod)
    }

    // -------------------------------------------------------------------------
    // Phase A (M4): Response Header & statusMessage NUL / Lone Surrogate Sanitization
    // -------------------------------------------------------------------------

    @Test
    fun execute_responseHeadersAndStatusMessage_sanitizeEmbeddedNullAndLoneSurrogates() {
        val harness = createHarness()
        val dirtyInfo = FakeUrlResponseInfo(
            statusCode = 200,
            statusText = "OK\u0000\uD800Msg",
            headersList = listOf(
                "X-Null\u0000Key" to "val\u0000with\uD800lone\uDC00surrogate"
            )
        )
        harness.engine.onBuildRequest = { req ->
            req.onStart = { req.callback.onResponseStarted(req, dirtyInfo) }
            req.onRead = { _, _ ->
                req.done = true
                req.callback.onSucceeded(req, dirtyInfo)
            }
        }

        val response = runAndAssertOnce(harness.executor, createCronetRequest(requestId = "sanitize-cronet"))
        assertNull(response.errorCode)

        fun assertSafeText(label: String, text: String) {
            assertFalse(text.contains('\u0000'), "$label must not contain embedded NUL")
            var i = 0
            while (i < text.length) {
                val ch = text[i]
                if (ch.isHighSurrogate()) {
                    assertTrue(i + 1 < text.length && text[i + 1].isLowSurrogate(), "$label must not contain lone high surrogate")
                    i += 2
                } else {
                    assertFalse(ch.isLowSurrogate(), "$label must not contain lone low surrogate")
                    i += 1
                }
            }
        }

        assertSafeText("statusMessage", assertNotNull(response.statusMessage))
        val headers = assertNotNull(response.headers)
        assertTrue(headers.isNotEmpty())
        for ((k, v) in headers) {
            assertSafeText("header key", assertNotNull(k))
            @Suppress("UNCHECKED_CAST")
            val values = v as List<String>
            for (item in values) {
                assertSafeText("header value", item)
            }
        }
    }

    @Test
    fun cancel_duringUrlRequestStart_defersUrlRequestCancelUntilStartReturns() {
        val harness = createHarness()
        val enteredStart = CountDownLatch(1)
        val cancelInvoked = CountDownLatch(1)
        val canceledInsideStart = AtomicBoolean(false)
        val pool = Executors.newSingleThreadExecutor()

        try {
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    enteredStart.countDown()
                    assertTrue(cancelInvoked.await(5, TimeUnit.SECONDS))
                    // urlRequest.cancel() must not be invoked before urlRequest.start() returns.
                    if (req.cancelCount > 0) {
                        canceledInsideStart.set(true)
                    }
                }
                req.onCancel = {
                    req.callback.onCanceled(req, null)
                }
            }

            pool.execute {
                assertTrue(enteredStart.await(5, TimeUnit.SECONDS))
                harness.executor.cancel("cancel-during-start")
                cancelInvoked.countDown()
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "cancel-during-start")
            )
            assertFalse(canceledInsideStart.get(), "urlRequest.cancel() must not run before urlRequest.start() returns")
            assertEquals("cancel", response.errorCode)
            assertEquals(1, harness.engine.createdRequests.single().cancelCount)
        } finally {
            pool.shutdownNow()
        }
    }

    @Test
    fun shutdown_afterFinishThenCancel_keepsOwnedExecutorAliveUntilNativeOnCanceledAndPreventsBufferReturn() {
        val fakeEngine = FakeCronetEngine()
        val redirectInfo = FakeUrlResponseInfo(
            statusCode = 302,
            statusText = "Found",
            headersList = listOf("Location" to "https://example.com/next")
        )
        val cancelCalled = CountDownLatch(1)
        val allowDelayedOnCanceled = CountDownLatch(1)
        val onCanceledCompleted = CountDownLatch(1)
        val delayedExecutorRef = AtomicReference<java.util.concurrent.Executor>()
        val delayedReqRef = AtomicReference<FakeUrlRequest>()
        val rejected = AtomicBoolean(false)

        fakeEngine.onBuildRequest = { req ->
            delayedExecutorRef.set(req.callbackExecutor)
            delayedReqRef.set(req)
            req.onStart = {
                req.callback.onRedirectReceived(req, redirectInfo, "https://example.com/next")
            }
            req.onCancel = {
                cancelCalled.countDown()
            }
        }

        val executor = CronetTurboHttpExecutor(
            clientManager = createTestCronetClientManager { fakeEngine },
            timerScheduler = ManualTimerScheduler()
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        val responseLatch = CountDownLatch(1)
        val responseRef = AtomicReference<TurboHttpResponse?>()
        executor.execute(createCronetRequest(requestId = "redir-delayed-cancel", followRedirects = false)) {
            responseRef.set(it)
            responseLatch.countDown()
        }

        assertTrue(responseLatch.await(5, TimeUnit.SECONDS))
        assertTrue(cancelCalled.await(5, TimeUnit.SECONDS))
        assertEquals(302L, responseRef.get()?.statusCode)

        // Shutdown immediately after 302 finishes, before native Cronet posts onCanceled.
        executor.shutdown()
        assertFalse(
            executor.isOwnedCallbackExecutorShutdown,
            "Owned callback executor must remain open until delayed native onCanceled drains"
        )

        // Now deliver the delayed onCanceled on the owned callback executor.
        allowDelayedOnCanceled.countDown()
        try {
            val req = assertNotNull(delayedReqRef.get())
            assertNotNull(delayedExecutorRef.get()).execute {
                try {
                    req.callback.onCanceled(req, redirectInfo)
                } finally {
                    onCanceledCompleted.countDown()
                }
            }
        } catch (_: java.util.concurrent.RejectedExecutionException) {
            rejected.set(true)
            onCanceledCompleted.countDown()
        }

        assertTrue(onCanceledCompleted.await(5, TimeUnit.SECONDS))
        assertFalse(rejected.get(), "Delayed onCanceled must not fail with RejectedExecutionException")
        assertTrue(
            executor.isOwnedCallbackExecutorShutdown,
            "Owned callback executor must shut down once delayed native onCanceled finishes"
        )
        assertEquals(0, executor.pooledBufferCount)
    }

    @Test
    fun shutdown_afterStage2Exceed_keepsBufferPoolEmptyEvenWhenDelayedOnCanceledArrives() {
        val harness = createHarness()
        val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val reqRef = AtomicReference<FakeUrlRequest>()

        harness.engine.onBuildRequest = { req ->
            reqRef.set(req)
            req.onStart = { req.callback.onResponseStarted(req, info) }
            req.onRead = { _, buffer ->
                buffer.put(ByteArray(32) { 1 })
                req.callback.onReadCompleted(req, info, buffer)
            }
            // Deliberately defer onCanceled until after shutdown()
            req.onCancel = {}
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "exceed-delayed-cancel", maxResponseBytes = 10L)
        )
        assertEquals("maxResponseBytesExceeded", response.errorCode)

        harness.executor.shutdown()
        assertEquals(0, harness.executor.pooledBufferCount)

        // Deliver delayed onCanceled after shutdown: pool must remain closed & empty.
        val req = assertNotNull(reqRef.get())
        req.callback.onCanceled(req, info)
        assertEquals(0, harness.executor.pooledBufferCount, "Closed buffer pool must not accept buffers after shutdown")
    }

    // -------------------------------------------------------------------------
    // Phase B (S1): Path-Independent Error Priority & Callback Exception Handling
    // -------------------------------------------------------------------------

    @Test
    fun execute_errorPriority_phaseTimerBeatsLaterFailureAndCallbackExceptionsReturnUnknown() {
        // 1. Phase timer firing beats subsequent onFailed(NetworkException)
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = {
                    req.callback.onFailed(
                        req,
                        null,
                        FakeNetworkException("Connection reset", NetworkException.ERROR_CONNECTION_RESET)
                    )
                }
            }
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "timer-beats-failed", connectTimeoutMs = 1000L)
            ) {
                assertTrue(harness.timerScheduler.fireNextActive())
            }
            assertEquals("connectionTimeout", response.errorCode)
        }

        // 2. Unexpected exception in onResponseStarted returns unknown and cleans up
        run {
            val harness = createHarness()
            val brokenInfo = Mockito.mock(org.chromium.net.UrlResponseInfo::class.java)
            Mockito.`when`(brokenInfo.httpStatusCode).thenReturn(200)
            Mockito.`when`(brokenInfo.allHeadersAsList).thenThrow(RuntimeException("Broken response info"))

            harness.engine.onBuildRequest = { req ->
                req.onStart = { req.callback.onResponseStarted(req, brokenInfo) }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }
            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "on-response-started-throw", maxResponseBytes = 100L)
            )
            assertEquals("unknown", response.errorCode)
            assertEquals("Broken response info", response.errorMessage)
            assertEquals(0, harness.timerScheduler.pendingCount)
        }
    }

    // -------------------------------------------------------------------------
    // Phase B (S2 & S4): Cronet Phase Timer Policies (3-A + 3-B1) & Redirect Rearm
    // -------------------------------------------------------------------------

    @Test
    fun execute_bodylessWithoutConnectTimeout_armsReceiveTimeoutToPreventIndefiniteTtfbHang() {
        for (connectTimeout in listOf(null, 0L, -100L)) {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "bodyless-ttfb-$connectTimeout",
                    method = "GET",
                    connectTimeoutMs = connectTimeout,
                    sendTimeoutMs = null,
                    receiveTimeoutMs = 2000L
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(2000L, active.delayMs, "Must arm receiveTimeout for bodyless TTFB when connectTimeout=$connectTimeout")
                harness.timerScheduler.advanceTimeBy(2000L)
                active.fire()
            }
            assertEquals("receiveTimeout", response.errorCode)
            assertEquals(1, harness.engine.createdRequests.single().cancelCount)
            assertEquals(0, harness.timerScheduler.pendingCount)
        }
    }

    @Test
    fun execute_zeroAndNegativeTimeouts_disableAllTimers() {
        for (disabled in listOf(0L, -1L)) {
            val harness = createHarness()
            val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    assertEquals(0, harness.timerScheduler.pendingCount)
                    req.callback.onResponseStarted(req, info)
                }
                req.onRead = { _, _ ->
                    assertEquals(0, harness.timerScheduler.pendingCount)
                    req.done = true
                    req.callback.onSucceeded(req, info)
                }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "disabled-$disabled",
                    connectTimeoutMs = disabled,
                    sendTimeoutMs = disabled,
                    receiveTimeoutMs = disabled
                )
            )
            assertNull(response.errorCode)
            assertEquals(0, harness.timerScheduler.handles.size)
        }
    }

    @Test
    fun execute_smallBodyUpload_transitionsToReceiveWhenConfiguredOrKeepsSendWhenReceiveUnset() {
        // Case 1 (Policy 3-B1): small body with both send=2000 and receive=5000 ->
        // transitions to receiveTimeout (5000ms) once all bytes are supplied, avoiding false sendTimeout on slow TTFB.
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    val provider = assertNotNull(req.uploadDataProvider)
                    // Entire 5-byte payload fits in a single read() call
                    FakeUploadDataSink(provider, chunkBufferSize = 64).readAll()
                }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "small-body-both",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "hello".encodeToByteArray(),
                    connectTimeoutMs = 1000L,
                    sendTimeoutMs = 2000L,
                    receiveTimeoutMs = 5000L
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(5000L, active.delayMs)
                harness.timerScheduler.advanceTimeBy(5000L)
                active.fire()
            }
            assertEquals("receiveTimeout", response.errorCode)
        }

        // Case 2 (Policy 3-B1): small body with send=2000 and receive=null/0 ->
        // keeps sendTimeout (2000ms) armed so stalled send never hangs indefinitely.
        for (receiveUnset in listOf(null, 0L, -10L)) {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    val provider = assertNotNull(req.uploadDataProvider)
                    FakeUploadDataSink(provider, chunkBufferSize = 64).readAll()
                }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "small-body-send-only-$receiveUnset",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "hello".encodeToByteArray(),
                    connectTimeoutMs = 1000L,
                    sendTimeoutMs = 2000L,
                    receiveTimeoutMs = receiveUnset
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(
                    2000L,
                    active.delayMs,
                    "Small body with receiveTimeout=$receiveUnset must keep sendTimeout armed"
                )
                active.fire()
            }
            assertEquals("sendTimeout", response.errorCode)
        }
    }

    @Test
    fun execute_followRedirect_rearmsConnectTimerAndHandles303BodyDropAnd307BodyRewind() {
        // 1. Standard 302 redirect cancels hop-1 timer and rearms hop-2 connectTimeout
        run {
            val harness = createHarness()
            val redirectInfo = FakeUrlResponseInfo(
                statusCode = 302,
                statusText = "Found",
                headersList = listOf("Location" to "https://example.com/hop2")
            )
            var hop1Handle: ManualTimerHandle? = null
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    hop1Handle = harness.timerScheduler.activeHandles.single()
                    req.callback.onRedirectReceived(req, redirectInfo, "https://example.com/hop2")
                }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "redir-rearm-connect",
                    connectTimeoutMs = 1500L,
                    receiveTimeoutMs = 3000L,
                    followRedirects = true
                )
            ) {
                val first = assertNotNull(hop1Handle)
                assertTrue(first.canceled, "Hop-1 connect timer must be canceled on redirect")
                val hop2 = harness.timerScheduler.activeHandles.single()
                assertNotSame(first, hop2, "Hop-2 must schedule a fresh connect timer")
                assertEquals(1500L, hop2.delayMs)
                hop2.fire()
            }
            assertEquals("connectionTimeout", response.errorCode)
        }

        // 2. POST -> 303 See Other (body dropped on next hop) with connectTimeout=null, receiveTimeout=2500 ->
        // must pre-arm receiveTimeout on hop 2 to prevent indefinite TTFB hang.
        run {
            val harness = createHarness()
            val redirect303 = FakeUrlResponseInfo(
                statusCode = 303,
                statusText = "See Other",
                headersList = listOf("Location" to "https://example.com/result")
            )
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    val provider = assertNotNull(req.uploadDataProvider)
                    FakeUploadDataSink(provider, chunkBufferSize = 64).readAll()
                    req.callback.onRedirectReceived(req, redirect303, "https://example.com/result")
                }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "redir-303-body-drop",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "payload".encodeToByteArray(),
                    connectTimeoutMs = null,
                    sendTimeoutMs = 1000L,
                    receiveTimeoutMs = 2500L,
                    followRedirects = true
                )
            ) {
                val hop2 = harness.timerScheduler.activeHandles.single()
                assertEquals(2500L, hop2.delayMs, "303 redirect without connectTimeout must arm receiveTimeout")
                harness.timerScheduler.advanceTimeBy(2500L)
                hop2.fire()
            }
            assertEquals("receiveTimeout", response.errorCode)
        }

        // 3. POST -> 307 Temporary Redirect rewinds upload provider, rearms timers, and resends full body
        run {
            val harness = createHarness()
            val payload = "307-cronet-resend-payload".encodeToByteArray()
            val redirect307 = FakeUrlResponseInfo(
                statusCode = 307,
                statusText = "Temporary Redirect",
                headersList = listOf("Location" to "https://example.com/hop2")
            )
            val finalInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
            val firstHopUploaded = AtomicReference<ByteArray>()
            val secondHopUploaded = AtomicReference<ByteArray>()
            var readDone = false

            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    val provider = assertNotNull(req.uploadDataProvider)
                    firstHopUploaded.set(FakeUploadDataSink(provider, chunkBufferSize = 8).readAll())
                    req.callback.onRedirectReceived(req, redirect307, "https://example.com/hop2")
                }
                req.onFollowRedirect = {
                    // Connect timer must be rearmed for hop 2 before upload rewind starts
                    val connectHandle = harness.timerScheduler.activeHandles.single()
                    assertEquals(1000L, connectHandle.delayMs)

                    val provider = assertNotNull(req.uploadDataProvider)
                    val sink = FakeUploadDataSink(provider, chunkBufferSize = 8)
                    provider.rewind(sink)
                    // Read first partial chunk -> must transition back to SENDING_BODY and arm sendTimeout (2000ms)
                    sink.readOneChunk()
                    assertEquals(2000L, harness.timerScheduler.activeHandles.single().delayMs)
                    secondHopUploaded.set(sink.readAll())
                    req.callback.onResponseStarted(req, finalInfo)
                }
                req.onRead = { _, _ ->
                    if (!readDone) {
                        readDone = true
                        req.done = true
                        req.callback.onSucceeded(req, finalInfo)
                    }
                }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "redir-307-rewind",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = payload,
                    connectTimeoutMs = 1000L,
                    sendTimeoutMs = 2000L,
                    receiveTimeoutMs = 3000L,
                    followRedirects = true
                )
            )
            assertNull(response.errorCode)
            assertEquals(200L, response.statusCode)
            assertContentEquals(payload, firstHopUploaded.get())
            assertContentEquals(payload, secondHopUploaded.get())
        }
    }

    @Test
    fun timeout_duringUrlRequestStart_defersUrlRequestCancelUntilStartReturns() {
        val harness = createHarness()
        val canceledInsideStart = AtomicBoolean(false)

        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                // Simulate connect timeout firing before urlRequest.start() returns
                assertTrue(harness.timerScheduler.fireNextActive())
                if (req.cancelCount > 0) {
                    canceledInsideStart.set(true)
                }
            }
            req.onCancel = {
                req.callback.onCanceled(req, null)
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(requestId = "timeout-during-start", connectTimeoutMs = 500L)
        )
        assertFalse(canceledInsideStart.get(), "Timeout must not call urlRequest.cancel() before urlRequest.start() returns")
        assertEquals("connectionTimeout", response.errorCode)
        assertEquals(1, harness.engine.createdRequests.single().cancelCount)
    }

    // -------------------------------------------------------------------------
    // Must Fix (M-1): Reentrant shutdown() from Engine Factory Hook
    // -------------------------------------------------------------------------

    @Test
    fun shutdown_reentrantFromEngineFactory_doesNotDeadlockAndCancelsRequest() {
        // 1. Factory invokes shutdown() on the async init worker and returns an engine
        run {
            val executorRef = AtomicReference<CronetTurboHttpExecutor>()
            val fakeEngine = FakeCronetEngine()
            val manager = createTestCronetClientManager {
                executorRef.get().shutdown()
                fakeEngine
            }
            val timerScheduler = ManualTimerScheduler()
            val executor = CronetTurboHttpExecutor(
                clientManager = manager,
                callbackExecutor = null,
                timerScheduler = timerScheduler
            )
            executor.ensureReady(Mockito.mock(Context::class.java))
            executorRef.set(executor)

            val resultLatch = CountDownLatch(1)
            val resultRef = AtomicReference<TurboHttpResponse>()
            val callbackCount = AtomicInteger(0)

            executor.execute(createCronetRequest(requestId = "cronet-reentrant-factory-shutdown")) { response ->
                callbackCount.incrementAndGet()
                resultRef.set(response)
                resultLatch.countDown()
            }

            assertTrue(resultLatch.await(5, TimeUnit.SECONDS), "Callback must complete without deadlock")
            assertEquals(1, callbackCount.get())
            assertEquals("cancel", resultRef.get()?.errorCode)
            assertEquals(0, executor.activeCallCount)
            assertEquals(0, fakeEngine.createdRequests.size, "UrlRequest must not start after factory shutdown")

            // Poll briefly for the callback finally block to finish releasing shutdown resources.
            val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
            while (!executor.isOwnedCallbackExecutorShutdown && System.nanoTime() < deadline) {
                Thread.sleep(10)
            }
            assertTrue(executor.isOwnedCallbackExecutorShutdown, "Owned callback executor must shut down after drain")
            assertTrue(timerScheduler.shutdownCalled)
        }

        // 2. Factory invokes shutdown() and then throws -> must not deadlock and cancel takes priority
        run {
            val executorRef = AtomicReference<CronetTurboHttpExecutor>()
            val manager = createTestCronetClientManager {
                executorRef.get().shutdown()
                throw IllegalStateException("Engine factory failed after triggering shutdown")
            }
            val timerScheduler = ManualTimerScheduler()
            val executor = CronetTurboHttpExecutor(
                clientManager = manager,
                callbackExecutor = null,
                timerScheduler = timerScheduler
            )
            executor.ensureReady(Mockito.mock(Context::class.java))
            executorRef.set(executor)

            val resultLatch = CountDownLatch(1)
            val resultRef = AtomicReference<TurboHttpResponse>()
            val callbackCount = AtomicInteger(0)

            executor.execute(createCronetRequest(requestId = "cronet-reentrant-factory-shutdown-throw")) { response ->
                callbackCount.incrementAndGet()
                resultRef.set(response)
                resultLatch.countDown()
            }

            assertTrue(resultLatch.await(5, TimeUnit.SECONDS), "Callback must complete without deadlock")
            assertEquals(1, callbackCount.get())
            assertEquals("cancel", resultRef.get()?.errorCode)
            assertEquals(0, executor.activeCallCount)
        }
    }

    // -------------------------------------------------------------------------
    // Must Fix (M-2): Native Registration Precedes Timer Arming on start()
    // -------------------------------------------------------------------------

    @Test
    fun start_timerFiringImmediatelyOnSchedule_doesNotShutdownCallbackExecutorBeforeUrlRequestStart() {
        val fakeEngine = FakeCronetEngine()
        val manager = createTestCronetClientManager { fakeEngine }
        manager.ensureReady(Mockito.mock(Context::class.java))
        // Pre-initialize engine so execute() enters startRequestWithEngine() directly.
        manager.acquireEngine()

        val executorRef = AtomicReference<CronetTurboHttpExecutor>()
        val shutdownThread = Executors.newSingleThreadExecutor()
        val shutdownFutureRef = AtomicReference<java.util.concurrent.Future<*>>()
        val executorWasShutdownDuringStart = AtomicBoolean(false)
        val terminalDelivered = CountDownLatch(1)

        val immediateFireScheduler = object : CronetTimerScheduler {
            override fun schedule(delayMs: Long, task: () -> Unit): CronetTimerHandle {
                // Simulate timer firing immediately upon scheduling before urlRequest.start() runs.
                task()
                // Concurrently run shutdown() and give it a brief window to release resources if unguarded.
                val future = shutdownThread.submit {
                    executorRef.get().shutdown()
                }
                shutdownFutureRef.set(future)
                // Wait briefly so if inFlightNativeCallbacks was still 0, shutdown() would shut down the executor.
                try {
                    future.get(150, TimeUnit.MILLISECONDS)
                } catch (_: java.util.concurrent.TimeoutException) {
                    // Expected if shutdown is still waiting or deferred until native terminal.
                }
                return object : CronetTimerHandle {
                    override fun cancel() {}
                }
            }

            override fun shutdown() {}
        }

        val executor = CronetTurboHttpExecutor(
            clientManager = manager,
            callbackExecutor = null,
            timerScheduler = immediateFireScheduler
        )
        executor.ensureReady(Mockito.mock(Context::class.java))
        executorRef.set(executor)

        fakeEngine.onBuildRequest = { req ->
            req.onStart = {
                executorWasShutdownDuringStart.set(executor.isOwnedCallbackExecutorShutdown)
            }
            req.onCancel = {
                req.callback.onCanceled(req, null)
                terminalDelivered.countDown()
            }
        }

        try {
            val responseRef = AtomicReference<TurboHttpResponse>()
            val resultLatch = CountDownLatch(1)
            executor.execute(
                createCronetRequest(requestId = "m2-immediate-timer-fire", connectTimeoutMs = 50L)
            ) { response ->
                responseRef.set(response)
                resultLatch.countDown()
            }

            assertTrue(resultLatch.await(5, TimeUnit.SECONDS))
            assertEquals("connectionTimeout", responseRef.get()?.errorCode)
            assertFalse(
                executorWasShutdownDuringStart.get(),
                "ownedCallbackExecutor must not be shut down before urlRequest.start() is invoked"
            )
            assertTrue(terminalDelivered.await(5, TimeUnit.SECONDS))
            assertNotNull(shutdownFutureRef.get()).get(5, TimeUnit.SECONDS)
            assertTrue(
                executor.isOwnedCallbackExecutorShutdown,
                "ownedCallbackExecutor must shut down once native terminal callback completes"
            )
        } finally {
            shutdownThread.shutdownNow()
        }
    }

    // -------------------------------------------------------------------------
    // Must Fix (M-3): Cancel Takes Priority Over Late Callbacks Before onCanceled
    // -------------------------------------------------------------------------

    @Test
    fun cancel_precedesLateCallbacksBeforeOnCanceled() {
        val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val redirInfo = FakeUrlResponseInfo(
            statusCode = 302,
            statusText = "Found",
            headersList = listOf("Location" to "https://example.com/hop2")
        )

        // 1. Late onRedirectReceived (followRedirects = true) after cancel -> must not followRedirect, must return cancel
        run {
            val harness = createHarness()
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req -> capturedReq = req }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "late-redir-follow", followRedirects = true)
            ) {
                harness.executor.cancel("late-redir-follow")
                // Deliver late redirect callback before onCanceled arrives
                capturedReq.callback.onRedirectReceived(capturedReq, redirInfo, "https://example.com/hop2")
                capturedReq.callback.onCanceled(capturedReq, null)
            }
            assertEquals("cancel", response.errorCode)
            assertEquals(0, capturedReq.followRedirectCount, "Must not followRedirect after cancel")
        }

        // 2. Late onRedirectReceived (followRedirects = false) after cancel -> must return cancel, not 302
        run {
            val harness = createHarness()
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req -> capturedReq = req }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "late-redir-nofollow", followRedirects = false)
            ) {
                harness.executor.cancel("late-redir-nofollow")
                capturedReq.callback.onRedirectReceived(capturedReq, redirInfo, "https://example.com/hop2")
                capturedReq.callback.onCanceled(capturedReq, null)
            }
            assertEquals("cancel", response.errorCode)
            assertNull(response.statusCode)
        }

        // 3. Late onResponseStarted after cancel -> must not read(), must return cancel
        run {
            val harness = createHarness()
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req -> capturedReq = req }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "late-response-started")
            ) {
                harness.executor.cancel("late-response-started")
                capturedReq.callback.onResponseStarted(capturedReq, okInfo)
                capturedReq.callback.onCanceled(capturedReq, null)
            }
            assertEquals("cancel", response.errorCode)
            assertTrue(capturedReq.readBuffers.isEmpty(), "Must not invoke read() after cancel")
            assertEquals(0, harness.executor.pooledBufferCount)
        }

        // 4. Late onReadCompleted after cancel -> must release buffer without next read() and return cancel
        run {
            val harness = createHarness()
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req ->
                capturedReq = req
                req.onStart = { req.callback.onResponseStarted(req, okInfo) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "late-read-completed")
            ) {
                assertEquals(1, capturedReq.readBuffers.size)
                harness.executor.cancel("late-read-completed")
                val buffer = capturedReq.readBuffers.first()
                buffer.put("chunk".encodeToByteArray())
                capturedReq.callback.onReadCompleted(capturedReq, okInfo, buffer)
                capturedReq.callback.onCanceled(capturedReq, null)
            }
            assertEquals("cancel", response.errorCode)
            assertEquals(1, capturedReq.readBuffers.size, "Must not schedule another read() after cancel")
            assertEquals(1, harness.executor.pooledBufferCount, "Leased buffer must be returned to pool")
        }

        // 5. Late onSucceeded after cancel -> must return cancel, not 200 OK
        run {
            val harness = createHarness()
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req ->
                capturedReq = req
                req.onStart = { req.callback.onResponseStarted(req, okInfo) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "late-succeeded")
            ) {
                harness.executor.cancel("late-succeeded")
                capturedReq.callback.onSucceeded(capturedReq, okInfo)
            }
            assertEquals("cancel", response.errorCode)
            assertNull(response.statusCode)
            assertEquals(1, harness.executor.pooledBufferCount, "Leased buffer must be returned on late onSucceeded")
        }

        // 6. Late onFailed after cancel -> must return cancel, not connectionError
        run {
            val harness = createHarness()
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req -> capturedReq = req }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "late-failed")
            ) {
                harness.executor.cancel("late-failed")
                capturedReq.callback.onFailed(
                    capturedReq,
                    null,
                    FakeNetworkException("Connection reset", NetworkException.ERROR_CONNECTION_RESET)
                )
            }
            assertEquals("cancel", response.errorCode)
        }

        // 7. Higher-priority maxResponseBytesExceeded and phase timer remain preserved if cancel arrives afterward
        run {
            val harness = createHarness()
            val bigInfo = FakeUrlResponseInfo(
                statusCode = 200,
                statusText = "OK",
                headersList = listOf("Content-Length" to "100")
            )
            lateinit var capturedReq: FakeUrlRequest
            harness.engine.onBuildRequest = { req ->
                capturedReq = req
                req.onStart = { req.callback.onResponseStarted(req, bigInfo) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(requestId = "exceed-before-cancel", maxResponseBytes = 10L)
            ) {
                harness.executor.cancel("exceed-before-cancel")
                capturedReq.callback.onCanceled(capturedReq, bigInfo)
            }
            assertEquals("maxResponseBytesExceeded", response.errorCode)
        }
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-1): Stale Canceled Timer Ignored by Generation Check
    // -------------------------------------------------------------------------

    @Test
    fun phaseTimer_staleCanceledTimerFiringAfterTransition_isIgnoredByGenerationCheck() {
        val harness = createHarness()
        val okInfo = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        lateinit var capturedReq: FakeUrlRequest
        var connectTimerHandle: ManualTimerHandle? = null

        harness.engine.onBuildRequest = { req ->
            capturedReq = req
            req.onStart = {
                connectTimerHandle = harness.timerScheduler.activeHandles.single()
                // Transition to RECEIVING before the stale connect timer callback executes.
                req.callback.onResponseStarted(req, okInfo)
            }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "stale-timer-generation",
                connectTimeoutMs = 1000L,
                receiveTimeoutMs = 3000L
            )
        ) {
            val staleConnect = assertNotNull(connectTimerHandle)
            assertTrue(staleConnect.canceled)
            // Simulate a timer task that had already started before future.cancel(false) took effect.
            staleConnect.fireEvenIfCanceled()
            assertEquals(0, capturedReq.cancelCount, "Stale timer must not cancel active request")

            // Complete normally to confirm stale timer did not complete the call with connectionTimeout.
            capturedReq.done = true
            capturedReq.callback.onSucceeded(capturedReq, okInfo)
        }

        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-4): Builder Configuration Exceptions Classification
    // -------------------------------------------------------------------------

    @Test
    fun execute_builderAddHeaderException_classifiesIllegalArgumentAsConnectionErrorAndUnexpectedAsUnknown() {
        // 1. IllegalArgumentException during addHeader -> connectionError
        run {
            val harness = createHarness()
            harness.engine.onAddHeader = { _, _ ->
                throw IllegalArgumentException("Restricted header rejected by Cronet")
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "builder-iae",
                    headers = mapOf("X-Test" to "value")
                )
            )
            assertEquals("connectionError", response.errorCode)
        }

        // 2. Unexpected Throwable during addHeader -> unknown
        run {
            val harness = createHarness()
            harness.engine.onAddHeader = { _, _ ->
                throw IllegalStateException("Unexpected internal builder error")
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "builder-ise",
                    headers = mapOf("X-Test" to "value")
                )
            )
            assertEquals("unknown", response.errorCode)
        }
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-6a): Body Request Without connectTimeout Pre-Arms Fallback Timer
    // -------------------------------------------------------------------------

    @Test
    fun execute_bodyRequestWithoutConnectTimeout_armsSendOrReceiveFallbackTimerToPreventConnectStall() {
        // 1. connectTimeoutMs=null/0 + sendTimeoutMs=2000 + receiveTimeoutMs=3000 -> arms sendTimeout (2000ms) up-front
        for (unsetConnect in listOf<Long?>(null, 0L)) {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "body-connect-fallback-send-$unsetConnect",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "payload".encodeToByteArray(),
                    connectTimeoutMs = unsetConnect,
                    sendTimeoutMs = 2000L,
                    receiveTimeoutMs = 3000L
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(2000L, active.delayMs)
                active.fire()
            }
            assertEquals("sendTimeout", response.errorCode)
        }

        // 2. connectTimeoutMs=null + sendTimeoutMs=null + receiveTimeoutMs=3000 -> arms receiveTimeout (3000ms) up-front
        run {
            val harness = createHarness()
            harness.engine.onBuildRequest = { req ->
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "body-connect-fallback-receive",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "payload".encodeToByteArray(),
                    connectTimeoutMs = null,
                    sendTimeoutMs = null,
                    receiveTimeoutMs = 3000L
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(3000L, active.delayMs)
                harness.timerScheduler.advanceTimeBy(3000L)
                active.fire()
            }
            assertEquals("receiveTimeout", response.errorCode)
        }

        // 3. 307 redirect preserving body with connectTimeoutMs=null + sendTimeoutMs=2000 -> rearms sendTimeout on hop 2
        run {
            val harness = createHarness()
            val redirect307 = FakeUrlResponseInfo(
                statusCode = 307,
                statusText = "Temporary Redirect",
                headersList = listOf("Location" to "https://example.com/hop2")
            )
            harness.engine.onBuildRequest = { req ->
                req.onStart = {
                    val provider = assertNotNull(req.uploadDataProvider)
                    FakeUploadDataSink(provider, chunkBufferSize = 64).readAll()
                    req.callback.onRedirectReceived(req, redirect307, "https://example.com/hop2")
                }
                req.onCancel = { req.callback.onCanceled(req, null) }
            }

            val response = runAndAssertOnce(
                harness.executor,
                createCronetRequest(
                    requestId = "body-307-fallback-send",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = "payload".encodeToByteArray(),
                    connectTimeoutMs = null,
                    sendTimeoutMs = 2000L,
                    receiveTimeoutMs = 3000L,
                    followRedirects = true
                )
            ) {
                val active = harness.timerScheduler.activeHandles.single()
                assertEquals(2000L, active.delayMs)
                active.fire()
            }
            assertEquals("sendTimeout", response.errorCode)
        }
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-6c): Non-Followed 3xx Skips Stage 1 Content-Length Check
    // -------------------------------------------------------------------------

    @Test
    fun execute_followRedirectsFalse_skipsStage1ContentLengthPreCheckBecauseBodyIsEmpty() {
        val harness = createHarness()
        val redirectInfo = FakeUrlResponseInfo(
            statusCode = 302,
            statusText = "Found",
            headersList = listOf(
                "Location" to "https://example.com/next",
                "Content-Length" to "999999"
            )
        )
        harness.engine.onBuildRequest = { req ->
            req.onStart = {
                req.callback.onRedirectReceived(req, redirectInfo, "https://example.com/next")
            }
            req.onCancel = { req.callback.onCanceled(req, redirectInfo) }
        }

        val response = runAndAssertOnce(
            harness.executor,
            createCronetRequest(
                requestId = "nofollow-302-large-cl",
                followRedirects = false,
                maxResponseBytes = 10L
            )
        )
        assertNull(response.errorCode)
        assertEquals(302L, response.statusCode)
        assertEquals(0, response.body?.size)
    }
}
