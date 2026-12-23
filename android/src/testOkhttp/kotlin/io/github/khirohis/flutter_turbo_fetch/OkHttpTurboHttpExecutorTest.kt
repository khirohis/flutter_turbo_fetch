package io.github.khirohis.flutter_turbo_fetch

import okhttp3.Call
import okhttp3.EventListener
import okhttp3.Headers
import okhttp3.Interceptor
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody
import okhttp3.ResponseBody.Companion.toResponseBody
import okhttp3.internal.http2.ConnectionShutdownException
import okhttp3.internal.http2.ErrorCode
import okhttp3.internal.http2.StreamResetException
import okio.Buffer
import okio.BufferedSource
import okio.Sink
import okio.Source
import okio.Timeout
import okio.buffer
import java.io.BufferedReader
import java.io.EOFException
import java.io.IOException
import java.io.InputStreamReader
import java.io.InterruptedIOException
import java.net.ConnectException
import java.net.InetAddress
import java.net.NoRouteToHostException
import java.net.ProtocolException
import java.net.ServerSocket
import java.net.SocketException
import java.net.SocketTimeoutException
import java.net.UnknownHostException
import java.net.UnknownServiceException
import java.security.cert.CertificateException
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import javax.net.ssl.SSLException
import kotlin.test.AfterTest
import kotlin.test.Test
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

internal class OkHttpTurboHttpExecutorTest {
    @AfterTest
    fun tearDown() {
        OkHttpClientManager.resetSharedForTesting()
    }

    private fun createDummyCall(canceled: Boolean = false): Call {
        return java.lang.reflect.Proxy.newProxyInstance(
            Call::class.java.classLoader,
            arrayOf(Call::class.java)
        ) { _, method, _ ->
            if (method.name == "isCanceled") canceled
            else null
        } as Call
    }

    private fun createRequest(
        requestId: String = "test-req",
        url: String = "https://example.com/api",
        method: String = "GET",
        headers: Map<String?, String?> = emptyMap(),
        body: ByteArray? = null,
        maxResponseBytes: Long? = null
    ): TurboHttpRequest {
        return TurboHttpRequest(
            requestId = requestId,
            url = url,
            method = method,
            headers = headers,
            body = body,
            connectTimeoutMs = 5000L,
            receiveTimeoutMs = 5000L,
            sendTimeoutMs = 5000L,
            followRedirects = true,
            allowBadCertificates = false,
            maxResponseBytes = maxResponseBytes
        )
    }

    private fun createInterceptedExecutor(interceptor: Interceptor): OkHttpTurboHttpExecutor {
        val client = OkHttpClient.Builder()
            .addInterceptor(interceptor)
            .build()
        return OkHttpTurboHttpExecutor(OkHttpClientManager(client))
    }

    private fun executeSync(
        executor: OkHttpTurboHttpExecutor,
        request: TurboHttpRequest
    ): TurboHttpResponse {
        val latch = CountDownLatch(1)
        val resultRef = AtomicReference<TurboHttpResponse>()
        val callCount = AtomicInteger(0)
        executor.execute(
            request = request,
            onResult = { response ->
                callCount.incrementAndGet()
                resultRef.set(response)
                latch.countDown()
            }
        )
        assertTrue(latch.await(5, TimeUnit.SECONDS), "Timed out waiting for OkHttpTurboHttpExecutor.execute")
        assertEquals(1, callCount.get(), "Callback must be invoked exactly once")
        assertEquals(0, executor.activeCallCount, "activeCalls must be empty after execution")
        assertFalse(executor.hasActiveCall(request.requestId), "activeCalls must not retain finished request")
        return assertNotNull(resultRef.get())
    }

    @Test
    fun classifyException_classifiesCanceledCall() {
        val executor = OkHttpTurboHttpExecutor()
        val call = createDummyCall(canceled = true)
        val result = executor.classifyException(call, IOException("Generic"), isSendingBody = false)
        assertEquals("cancel", result)
    }

    @Test
    fun classifyException_classifiesTimeoutsCorrectly() {
        val executor = OkHttpTurboHttpExecutor()
        val call = createDummyCall(canceled = false)

        // Connect timeout
        val connectTimeout = SocketTimeoutException("failed to connect")
        assertEquals("connectionTimeout", executor.classifyException(call, connectTimeout, isSendingBody = false))

        // Send timeout
        val sendTimeout = SocketTimeoutException("write timed out")
        assertEquals("sendTimeout", executor.classifyException(call, sendTimeout, isSendingBody = true))

        // Receive timeout
        val receiveTimeout = SocketTimeoutException("timeout reading from source")
        assertEquals("receiveTimeout", executor.classifyException(call, receiveTimeout, isSendingBody = false))

        // InterruptedIOException timeout
        val interruptedTimeout = InterruptedIOException("timeout")
        assertEquals("sendTimeout", executor.classifyException(call, interruptedTimeout, isSendingBody = true))
        assertEquals("receiveTimeout", executor.classifyException(call, interruptedTimeout, isSendingBody = false))

        // InterruptedIOException cancel
        val interruptedCancel = InterruptedIOException("thread interrupted")
        assertEquals("cancel", executor.classifyException(call, interruptedCancel, isSendingBody = false))
    }

    @Test
    fun classifyException_classifiesCertificateAndConnectionErrors() {
        val executor = OkHttpTurboHttpExecutor()
        val call = createDummyCall(canceled = false)

        val sslException = SSLException("Handshake failed")
        assertEquals("badCertificate", executor.classifyException(call, sslException, isSendingBody = false))

        val certCauseException = IOException("Cert failed", CertificateException("Untrusted"))
        assertEquals("badCertificate", executor.classifyException(call, certCauseException, isSendingBody = false))

        val nestedCertCauseException = IOException(
            "Wrapped IO",
            RuntimeException("Intermediate wrapper", CertificateException("Nested untrusted cert"))
        )
        assertEquals("badCertificate", executor.classifyException(call, nestedCertCauseException, isSendingBody = false))

        val nestedSslCauseException = IOException(
            "Wrapped SSL",
            IllegalStateException("Intermediate wrapper", SSLException("Nested handshake failure"))
        )
        assertEquals("badCertificate", executor.classifyException(call, nestedSslCauseException, isSendingBody = false))

        assertEquals("connectionError", executor.classifyException(call, UnknownHostException("example.invalid"), false))
        assertEquals("connectionError", executor.classifyException(call, ConnectException("Connection refused"), false))
        assertEquals("connectionError", executor.classifyException(call, NoRouteToHostException("No route"), false))
        assertEquals("connectionError", executor.classifyException(call, SocketException("Socket closed"), false))
        assertEquals("connectionError", executor.classifyException(call, ProtocolException("Invalid HTTP"), false))
        assertEquals("connectionError", executor.classifyException(call, UnknownServiceException("Unknown service"), false))

        val genericIo = IOException("Unexpected EOF")
        assertEquals("unknown", executor.classifyException(call, genericIo, isSendingBody = false))
    }

    @Test
    fun execute_invalidUrl_returnsConnectionErrorWithoutInvokingFactory() {
        val factoryCalls = AtomicInteger(0)
        val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
            factoryCalls.incrementAndGet()
            builder.build()
        })
        val executor = OkHttpTurboHttpExecutor(manager)
        val response = executeSync(
            executor = executor,
            request = createRequest(url = "http://[::1")
        )

        assertEquals("connectionError", response.errorCode)
        assertNotNull(response.errorMessage)
        assertEquals(0, factoryCalls.get(), "Client factory must not be invoked for invalid requests")
    }

    @Test
    fun execute_factoryThrowsException_returnsUnknownError() {
        val manager = OkHttpClientManager(OkHttpClientFactory {
            throw IllegalStateException("Custom TrustManager initialization failed")
        })
        val executor = OkHttpTurboHttpExecutor(manager)

        val response = executeSync(executor, createRequest(requestId = "factory-error-req"))
        assertEquals("unknown", response.errorCode)
        assertEquals("Custom TrustManager initialization failed", response.errorMessage)
        assertFalse(manager.isInitialized)
    }

    @Test
    fun ensureReady_doesNotTriggerLazyClientCreation() {
        val factoryCalls = AtomicInteger(0)
        val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
            factoryCalls.incrementAndGet()
            builder.build()
        })
        val executor = OkHttpTurboHttpExecutor(manager)

        executor.ensureReady(null)
        assertEquals(0, factoryCalls.get())
        assertFalse(manager.isInitialized)
    }

    @Test
    fun execute_invalidHeaderCharacters_returnsConnectionErrorSafelyWithoutCrash() {
        val executor = OkHttpTurboHttpExecutor()
        val invalidHeaders: Map<String?, String?> = mapOf("X-Invalid\r\nHeader" to "value\r\ninjection")

        val response = executeSync(
            executor = executor,
            request = createRequest(headers = invalidHeaders)
        )

        assertEquals("connectionError", response.errorCode)
    }

    @Test
    fun cancel_cancelsInFlightRequest() {
        val requestStarted = CountDownLatch(1)
        val allowFinish = CountDownLatch(1)

        val executor = createInterceptedExecutor { chain ->
            requestStarted.countDown()
            allowFinish.await(5, TimeUnit.SECONDS)
            if (chain.call().isCanceled()) {
                throw IOException("Canceled")
            }
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val resultLatch = CountDownLatch(1)
        val resultRef = AtomicReference<TurboHttpResponse>()
        val callCount = AtomicInteger(0)

        executor.execute(
            request = createRequest(requestId = "cancel-target"),
            onResult = { response ->
                callCount.incrementAndGet()
                resultRef.set(response)
                resultLatch.countDown()
            }
        )

        assertTrue(requestStarted.await(5, TimeUnit.SECONDS))
        executor.cancel("cancel-target")
        allowFinish.countDown()

        assertTrue(resultLatch.await(5, TimeUnit.SECONDS))
        assertEquals("cancel", resultRef.get()?.errorCode)
        assertEquals(1, callCount.get(), "Callback must be invoked exactly once on cancel")
        assertEquals(0, executor.activeCallCount, "activeCalls must be cleared after cancellation")
        assertFalse(executor.hasActiveCall("cancel-target"))
    }

    @Test
    fun cancel_immediatelyAfterExecute_cancelsSafelyAndInvokesCallbackExactlyOnce() {
        val allowFinish = CountDownLatch(1)

        val executor = createInterceptedExecutor { chain ->
            allowFinish.await(5, TimeUnit.SECONDS)
            if (chain.call().isCanceled()) {
                throw IOException("Canceled")
            }
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val resultLatch = CountDownLatch(1)
        val resultRef = AtomicReference<TurboHttpResponse>()
        val callCount = AtomicInteger(0)

        executor.execute(
            request = createRequest(requestId = "race-cancel"),
            onResult = { response ->
                callCount.incrementAndGet()
                resultRef.set(response)
                resultLatch.countDown()
            }
        )

        // Cancel immediately right after execute (testing race before/during request dispatch)
        executor.cancel("race-cancel")
        allowFinish.countDown()

        assertTrue(resultLatch.await(5, TimeUnit.SECONDS))
        assertEquals("cancel", resultRef.get()?.errorCode)
        assertEquals(1, callCount.get(), "Callback must be invoked exactly once under immediate cancellation")
        assertEquals(0, executor.activeCallCount)
        assertFalse(executor.hasActiveCall("race-cancel"))
    }

    @Test
    fun shutdown_cancelsInFlightRequestsWithoutShuttingDownSharedClient() {
        val requestStarted = CountDownLatch(1)
        val allowFinish = CountDownLatch(1)
        val sharedClient = OkHttpClient.Builder()
            .addInterceptor { chain ->
                if (chain.request().url.encodedPath == "/after-detach") {
                    return@addInterceptor Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(200)
                        .message("OK")
                        .body("alive".toByteArray().toResponseBody("text/plain".toMediaType()))
                        .build()
                }
                requestStarted.countDown()
                allowFinish.await(5, TimeUnit.SECONDS)
                if (chain.call().isCanceled()) {
                    throw IOException("Canceled")
                }
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                    .build()
            }
            .build()
        val sharedManager = OkHttpClientManager(sharedClient)
        val executor = OkHttpTurboHttpExecutor(sharedManager)

        val resultLatch = CountDownLatch(1)
        val resultRef = AtomicReference<TurboHttpResponse>()
        val callCount = AtomicInteger(0)

        executor.execute(
            request = createRequest(requestId = "shutdown-target"),
            onResult = { response ->
                callCount.incrementAndGet()
                resultRef.set(response)
                resultLatch.countDown()
            }
        )

        assertTrue(requestStarted.await(5, TimeUnit.SECONDS))
        // Shutdown cancels active calls on this executor while keeping the shared OkHttpClient alive.
        executor.shutdown()
        allowFinish.countDown()

        assertTrue(resultLatch.await(5, TimeUnit.SECONDS))
        assertEquals("cancel", resultRef.get()?.errorCode)
        assertEquals(1, callCount.get(), "Callback must be invoked exactly once on shutdown cancellation")
        assertEquals(0, executor.activeCallCount)
        assertFalse(sharedClient.dispatcher.executorService.isShutdown)

        val nextExecutor = OkHttpTurboHttpExecutor(sharedManager)
        val nextResponse = executeSync(
            executor = nextExecutor,
            request = createRequest(requestId = "post-detach", url = "https://example.com/after-detach")
        )
        assertNull(nextResponse.errorCode)
        assertEquals(200L, nextResponse.statusCode)
    }

    @Test
    fun execute_maxResponseBytesNull_returnsFullBodyAndHeaders() {
        val expectedBytes = "turbo-fetch-payload".encodeToByteArray()

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(201)
                .message("Created")
                .addHeader("X-Custom", "v1")
                .addHeader("X-Custom", "v2")
                .body(expectedBytes.toResponseBody("application/octet-stream".toMediaType()))
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = null))
        assertNull(response.errorCode)
        assertEquals(201L, response.statusCode)
        assertEquals("Created", response.statusMessage)
        assertContentEquals(expectedBytes, response.body)
        assertEquals(listOf("v1", "v2"), response.headers?.get("x-custom"))
    }

    @Test
    fun execute_maxResponseBytesExceededByContentLength_returnsExceededError() {
        val payload = ByteArray(100) { 1 }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(payload.toResponseBody("application/octet-stream".toMediaType()))
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = 50L))
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        assertNull(response.body)
    }

    @Test
    fun execute_maxResponseBytesExceededWhenContentLengthUnknown_returnsExceededError() {
        val payload = ByteArray(64) { 2 }

        // Simulate streaming response with unknown contentLength (-1L)
        val unknownLengthBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = Buffer().write(payload)
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(unknownLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = 32L))
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        assertNull(response.body)
    }

    @Test
    fun execute_maxResponseBytesExactBoundary_succeeds() {
        val payload = ByteArray(32) { 3 }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(payload.toResponseBody("application/octet-stream".toMediaType()))
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = 32L))
        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_maxResponseBytesLongMaxValue_returnsFullBodyWithoutTruncation() {
        val payload = "full-body-at-long-max-value".encodeToByteArray()

        // Use unknown contentLength (-1L) so source reading path is fully exercised
        val unknownLengthBody = object : ResponseBody() {
            override fun contentType() = "text/plain".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = Buffer().write(payload)
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(unknownLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = Long.MAX_VALUE))
        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_unknownContentLengthExactBoundaryLargePayload_succeeds() {
        val payload = ByteArray(128 * 1024) { index -> (index and 0xFF).toByte() }
        val unknownLengthBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = Buffer().write(payload)
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(unknownLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = payload.size.toLong()))
        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_unknownContentLengthExceedingLimit_abortsWithoutReadingEntireStream() {
        val totalStreamBytes = 1024 * 1024L // 1 MiB
        val limitBytes = 64 * 1024L // 64 KiB
        var bytesProduced = 0L

        val countingSource = object : Source {
            override fun read(sink: Buffer, byteCount: Long): Long {
                val remaining = totalStreamBytes - bytesProduced
                if (remaining <= 0L) return -1L
                val toWrite = minOf(byteCount, remaining, 16 * 1024L).toInt()
                sink.write(ByteArray(toWrite) { 7 })
                bytesProduced += toWrite
                return toWrite.toLong()
            }

            override fun timeout(): Timeout = Timeout.NONE
            override fun close() {}
        }

        val unknownLengthBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = countingSource.buffer()
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(unknownLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = limitBytes))
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        assertNull(response.body)
        assertTrue(
            bytesProduced < totalStreamBytes / 2,
            "Expected stream read to abort early, but read $bytesProduced / $totalStreamBytes bytes"
        )
    }

    @Test
    fun execute_knownContentLengthWithExtraTrailingBytes_returnsExceededError() {
        val actualPayload = ByteArray(40) { 9 }
        val mismatchedLengthBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = 32L
            override fun source(): BufferedSource = Buffer().write(actualPayload)
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(mismatchedLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = 32L))
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        assertNull(response.body)
    }

    @Test
    fun execute_knownContentLengthLargePayloadWithNullLimit_returnsFullBody() {
        val payload = ByteArray(200 * 1024) { index -> ((index * 31) and 0xFF).toByte() }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(payload.toResponseBody("application/octet-stream".toMediaType()))
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = null))
        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_unknownContentLengthLargePayloadWithNullLimit_returnsFullBody() {
        val payload = ByteArray(200 * 1024) { index -> ((index * 17) and 0xFF).toByte() }
        val unknownLengthBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = Buffer().write(payload)
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(unknownLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = null))
        assertNull(response.errorCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_responseCloseThrowsAfterBodyRead_invokesCallbackOnceWithSuccessResponse() {
        val payload = "safe-body".encodeToByteArray()
        val throwingCloseBody = object : ResponseBody() {
            override fun contentType() = "text/plain".toMediaType()
            override fun contentLength(): Long = payload.size.toLong()
            override fun source(): BufferedSource = Buffer().write(payload)
            override fun close() {
                throw IOException("Simulated close failure")
            }
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(throwingCloseBody)
                .build()
        }

        val response = executeSync(executor, createRequest())
        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertContentEquals(payload, response.body)
    }

    @Test
    fun execute_hugeSpoofedContentLengthWithEmptyStream_doesNotOomAndHandlesSafely() {
        val spoofedHugeBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = 512L * 1024L * 1024L // 512 MiB
            override fun source(): BufferedSource = Buffer() // Empty stream
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(spoofedHugeBody)
                .build()
        }

        val response = executeSync(executor, createRequest(maxResponseBytes = null))
        assertNull(response.errorCode)
        assertNotNull(response.body)
        assertEquals(0, response.body.size)
    }

    @Test
    fun execute_unexpectedRuntimeExceptionDuringResponseRead_returnsUnknownErrorSafely() {
        val failingBody = object : ResponseBody() {
            override fun contentType() = "text/plain".toMediaType()
            override fun contentLength(): Long = 10L
            override fun source(): BufferedSource {
                throw IllegalStateException("Corrupted internal buffer state")
            }
        }

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(failingBody)
                .build()
        }

        val response = executeSync(executor, createRequest())
        assertEquals("unknown", response.errorCode)
        assertNotNull(response.errorMessage)
    }

    @Test
    fun execute_postWithRequestBody_transmitsPayloadCorrectly() {
        val requestPayload = "turbo-post-payload".encodeToByteArray()
        val capturedPayload = AtomicReference<ByteArray>()

        val executor = createInterceptedExecutor { chain ->
            val request = chain.request()
            assertEquals("POST", request.method)
            val sink = Buffer()
            request.body?.writeTo(sink)
            capturedPayload.set(sink.readByteArray())

            Response.Builder()
                .request(request)
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("response-ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val response = executeSync(
            executor = executor,
            request = createRequest(method = "POST", body = requestPayload)
        )

        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertContentEquals(requestPayload, capturedPayload.get())
    }

    @Test
    fun execute_postWithNullBody_fallsBackToEmptyRequestBodySafely() {
        val capturedBodyLength = AtomicReference<Long>()

        val executor = createInterceptedExecutor { chain ->
            val request = chain.request()
            assertEquals("POST", request.method)
            capturedBodyLength.set(request.body?.contentLength())

            Response.Builder()
                .request(request)
                .protocol(Protocol.HTTP_2)
                .code(204)
                .message("No Content")
                .body(ByteArray(0).toResponseBody(null))
                .build()
        }

        val response = executeSync(
            executor = executor,
            request = createRequest(method = "POST", body = null)
        )

        assertNull(response.errorCode)
        assertEquals(204L, response.statusCode)
        assertEquals(0L, capturedBodyLength.get())
        assertNotNull(response.body)
        assertEquals(0, response.body.size)
    }

    @Test
    fun execute_emptyResponseBody_returnsEmptyByteArraySafely() {
        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val response = executeSync(executor, createRequest())
        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertNotNull(response.body)
        assertEquals(0, response.body.size)
    }

    @Test
    fun execute_timeoutDuringBodyWrite_returnsSendTimeout() {
        val payload = "payload-causing-write-timeout".encodeToByteArray()

        val executor = createInterceptedExecutor { chain ->
            val request = chain.request()
            val requestBody = request.body ?: throw IOException("Missing request body")

            // Simulate socket timeout during request body streaming
            val failingSink = object : Sink {
                override fun write(source: Buffer, byteCount: Long) {
                    throw SocketTimeoutException("Write timed out sending request body")
                }

                override fun flush() {}
                override fun timeout(): Timeout = Timeout.NONE
                override fun close() {}
            }

            requestBody.writeTo(failingSink.buffer())

            // Unreachable in expected flow
            chain.proceed(request)
        }

        val response = executeSync(
            executor = executor,
            request = createRequest(method = "POST", body = payload)
        )

        assertEquals("sendTimeout", response.errorCode)
        assertNotNull(response.errorMessage)
    }

    // -------------------------------------------------------------------------
    // Phase A (M1): Shutdown, Duplicate requestId, Reentrancy & Lifecycle
    // -------------------------------------------------------------------------

    @Test
    fun shutdown_makesExecutorIrreversible_andReturnsCancelBeforeValidationAndFactory() {
        val factoryCalls = AtomicInteger(0)
        val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
            factoryCalls.incrementAndGet()
            builder.build()
        })
        val executor = OkHttpTurboHttpExecutor(manager)

        executor.shutdown()
        // Idempotent second shutdown must also succeed safely.
        executor.shutdown()

        for (request in listOf(
            createRequest(requestId = "", url = "ftp://invalid"),
            createRequest(requestId = "after-shutdown-invalid", url = "https://user:pass@example.com/"),
            createRequest(requestId = "after-shutdown-valid", url = "https://example.com/ok")
        )) {
            val response = executeSync(executor, request)
            assertEquals("cancel", response.errorCode, "Shutdown executor must return cancel before validation")
            assertNull(response.body)
        }
        assertEquals(0, factoryCalls.get(), "Client factory must never be called after shutdown")
    }

    @Test
    fun execute_duplicateRequestIds_cancelAndShutdownAffectAllEntriesWithoutOrphaning() {
        // 1. cancel(id) cancels both concurrent calls sharing the same requestId.
        run {
            val started = CountDownLatch(2)
            val allowFinish = CountDownLatch(1)
            val executor = createInterceptedExecutor { chain ->
                started.countDown()
                allowFinish.await(5, TimeUnit.SECONDS)
                if (chain.call().isCanceled()) {
                    throw IOException("Canceled")
                }
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                    .build()
            }

            val done = CountDownLatch(2)
            val results = Collections.synchronizedList(mutableListOf<TurboHttpResponse>())
            repeat(2) {
                executor.execute(createRequest(requestId = "dup-cancel")) { response ->
                    results.add(response)
                    done.countDown()
                }
            }

            assertTrue(started.await(5, TimeUnit.SECONDS))
            assertEquals(2, executor.activeCallCount)
            executor.cancel("dup-cancel")
            allowFinish.countDown()

            assertTrue(done.await(5, TimeUnit.SECONDS))
            assertEquals(2, results.size)
            assertTrue(results.all { it.errorCode == "cancel" }, "All duplicate requestId entries must be canceled")
            assertEquals(0, executor.activeCallCount)
            assertFalse(executor.hasActiveCall("dup-cancel"))
        }

        // 2. Completing one duplicate entry must not remove the second entry from tracking.
        run {
            val secondStarted = CountDownLatch(1)
            val releaseSecond = CountDownLatch(1)
            val requestSeq = AtomicInteger(0)
            val executor = createInterceptedExecutor { chain ->
                if (requestSeq.incrementAndGet() == 1) {
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(200)
                        .message("OK")
                        .body("first".toByteArray().toResponseBody("text/plain".toMediaType()))
                        .build()
                } else {
                    secondStarted.countDown()
                    releaseSecond.await(5, TimeUnit.SECONDS)
                    if (chain.call().isCanceled()) {
                        throw IOException("Canceled")
                    }
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(200)
                        .message("OK")
                        .body("second".toByteArray().toResponseBody("text/plain".toMediaType()))
                        .build()
                }
            }

            val firstDone = CountDownLatch(1)
            val secondDone = CountDownLatch(1)
            val firstResponse = AtomicReference<TurboHttpResponse>()
            val secondResponse = AtomicReference<TurboHttpResponse>()

            executor.execute(createRequest(requestId = "dup-partial")) {
                firstResponse.set(it)
                firstDone.countDown()
            }
            executor.execute(createRequest(requestId = "dup-partial")) {
                secondResponse.set(it)
                secondDone.countDown()
            }

            assertTrue(firstDone.await(5, TimeUnit.SECONDS))
            assertTrue(secondStarted.await(5, TimeUnit.SECONDS))
            assertNull(firstResponse.get().errorCode)
            assertTrue(executor.hasActiveCall("dup-partial"), "Second duplicate entry must remain tracked")
            assertEquals(1, executor.activeCallCount)

            executor.cancel("dup-partial")
            releaseSecond.countDown()

            assertTrue(secondDone.await(5, TimeUnit.SECONDS))
            assertEquals("cancel", secondResponse.get().errorCode)
            assertEquals(0, executor.activeCallCount)
        }

        // 3. shutdown() cancels all duplicate requestId entries.
        run {
            val started = CountDownLatch(2)
            val allowFinish = CountDownLatch(1)
            val executor = createInterceptedExecutor { chain ->
                started.countDown()
                allowFinish.await(5, TimeUnit.SECONDS)
                if (chain.call().isCanceled()) {
                    throw IOException("Canceled")
                }
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                    .build()
            }

            val done = CountDownLatch(2)
            val results = Collections.synchronizedList(mutableListOf<TurboHttpResponse>())
            repeat(2) {
                executor.execute(createRequest(requestId = "dup-shutdown")) { response ->
                    results.add(response)
                    done.countDown()
                }
            }

            assertTrue(started.await(5, TimeUnit.SECONDS))
            executor.shutdown()
            allowFinish.countDown()

            assertTrue(done.await(5, TimeUnit.SECONDS))
            assertEquals(2, results.size)
            assertTrue(results.all { it.errorCode == "cancel" })
            assertEquals(0, executor.activeCallCount)
        }
    }

    @Test
    fun cancel_emptyRequestId_isNoOpAndDoesNotAffectInFlightRequests() {
        val started = CountDownLatch(1)
        val allowFinish = CountDownLatch(1)
        val executor = createInterceptedExecutor { chain ->
            started.countDown()
            allowFinish.await(5, TimeUnit.SECONDS)
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("alive".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val done = CountDownLatch(1)
        val responseRef = AtomicReference<TurboHttpResponse>()
        executor.execute(createRequest(requestId = "keep-alive")) {
            responseRef.set(it)
            done.countDown()
        }

        assertTrue(started.await(5, TimeUnit.SECONDS))
        executor.cancel("")
        allowFinish.countDown()

        assertTrue(done.await(5, TimeUnit.SECONDS))
        assertNull(responseRef.get().errorCode)
        assertEquals(200L, responseRef.get().statusCode)
    }

    @Test
    fun shutdown_reentrantFromCompletionCallback_andConcurrentShutdownCalls_completeWithoutDeadlock() {
        val started = CountDownLatch(1)
        val allowFinish = CountDownLatch(1)
        val client = OkHttpClient.Builder()
            .eventListener(object : EventListener() {
                override fun canceled(call: Call) {
                    allowFinish.countDown()
                }
            })
            .addInterceptor { chain ->
                started.countDown()
                allowFinish.await(5, TimeUnit.SECONDS)
                if (chain.call().isCanceled()) {
                    throw IOException("Canceled")
                }
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                    .build()
            }
            .build()
        val executor = OkHttpTurboHttpExecutor(OkHttpClientManager(client))

        val callbackFinished = AtomicBoolean(false)
        val callbackLatch = CountDownLatch(1)
        val responseRef = AtomicReference<TurboHttpResponse>()
        executor.execute(createRequest(requestId = "reentrant-shutdown")) { response ->
            responseRef.set(response)
            executor.shutdown()
            callbackFinished.set(true)
            callbackLatch.countDown()
        }

        assertTrue(started.await(5, TimeUnit.SECONDS))

        val pool = Executors.newFixedThreadPool(2)
        val shutdownDone = CountDownLatch(2)
        val bothSawCompleted = AtomicBoolean(true)
        try {
            repeat(2) {
                pool.execute {
                    try {
                        executor.shutdown()
                        if (!callbackFinished.get()) {
                            bothSawCompleted.set(false)
                        }
                    } finally {
                        shutdownDone.countDown()
                    }
                }
            }
            assertTrue(callbackLatch.await(5, TimeUnit.SECONDS), "Reentrant shutdown in callback must not deadlock")
            assertTrue(shutdownDone.await(5, TimeUnit.SECONDS), "Concurrent shutdown calls must all return")
            assertEquals("cancel", responseRef.get().errorCode)
            assertTrue(callbackFinished.get())
            assertTrue(bothSawCompleted.get(), "Concurrent shutdown callers must wait until in-flight callbacks drain")
        } finally {
            allowFinish.countDown()
            pool.shutdownNow()
        }
    }

    // -------------------------------------------------------------------------
    // Phase A (M2): maxResponseBytes Boundary Cases & OOM Defense
    // -------------------------------------------------------------------------

    @Test
    fun execute_maxResponseBytesNegativeAndZero_allowEmptyBodyAndRejectNonEmptyWithObservedValues() {
        for (limit in listOf(-1L, 0L)) {
            // Empty body succeeds
            val emptyExecutor = createInterceptedExecutor { chain ->
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                    .build()
            }
            val emptyRes = executeSync(emptyExecutor, createRequest(requestId = "empty-$limit", maxResponseBytes = limit))
            assertNull(emptyRes.errorCode)
            assertEquals(0, emptyRes.body?.size)

            // 1-byte body fails with limit (0) and observed size in message
            val nonEmptyExecutor = createInterceptedExecutor { chain ->
                val unknownBody = object : ResponseBody() {
                    override fun contentType() = "application/octet-stream".toMediaType()
                    override fun contentLength(): Long = -1L
                    override fun source(): BufferedSource = Buffer().writeByte(0x41)
                }
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(unknownBody)
                    .build()
            }
            val exceededRes = executeSync(nonEmptyExecutor, createRequest(requestId = "one-byte-$limit", maxResponseBytes = limit))
            assertEquals("maxResponseBytesExceeded", exceededRes.errorCode)
            assertNull(exceededRes.body)
            val msg = assertNotNull(exceededRes.errorMessage)
            assertTrue(msg.contains("0"), "Error message must include normalized limit 0: $msg")
            assertTrue(msg.contains("1"), "Error message must include observed byte count: $msg")
        }
    }

    @Test
    fun execute_maxResponseBytes_excludesHead204And304FromStage1ContentLengthCheck() {
        val cases = listOf(
            Triple("HEAD", 200, "OK"),
            Triple("GET", 204, "No Content"),
            Triple("GET", 304, "Not Modified")
        )
        for ((method, statusCode, message) in cases) {
            val executor = createInterceptedExecutor { chain ->
                val declaredLargeEmptyBody = object : ResponseBody() {
                    override fun contentType() = "application/octet-stream".toMediaType()
                    override fun contentLength(): Long = 1000L
                    override fun source(): BufferedSource = Buffer()
                }
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(statusCode)
                    .message(message)
                    .header("Content-Length", "1000")
                    .body(declaredLargeEmptyBody)
                    .build()
            }

            val response = executeSync(
                executor,
                createRequest(requestId = "exclude-$method-$statusCode", method = method, maxResponseBytes = 10L)
            )
            assertNull(response.errorCode, "Stage 1 Content-Length check must be excluded for $method $statusCode")
            assertEquals(statusCode.toLong(), response.statusCode)
            assertEquals(0, response.body?.size)
        }
    }

    @Test
    fun execute_maxResponseBytes_final3xxWithoutLocationStillEnforcesStage1() {
        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(302)
                .message("Found")
                .header("Content-Length", "100")
                .body(ByteArray(100) { 1 }.toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val response = executeSync(
            executor,
            createRequest(requestId = "final-3xx", maxResponseBytes = 10L)
        )
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        val msg = assertNotNull(response.errorMessage)
        assertTrue(msg.contains("10"), "Error message must include limit: $msg")
        assertTrue(msg.contains("100"), "Error message must include declared Content-Length: $msg")
    }

    @Test
    fun execute_maxResponseBytes_conflictingOrInvalidContentLengthFallsBackToStage2ActualBytes() {
        val invalidHeaderCases: List<Pair<String, List<String>>> = listOf(
            "conflicting" to listOf("10", "100"),
            "non-numeric" to listOf("abc"),
            "negative" to listOf("-5"),
            "comma-separated" to listOf("100, 100"),
            "overflow" to listOf("99999999999999999999999999999")
        )

        for ((label, headerValues) in invalidHeaderCases) {
            // Actual body within limit -> must succeed (Stage 1 skipped)
            val okPayload = ByteArray(4) { 1 }
            val okExecutor = createInterceptedExecutor { chain ->
                val builder = Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(object : ResponseBody() {
                        override fun contentType() = "application/octet-stream".toMediaType()
                        override fun contentLength(): Long = headerValues.last().toLongOrNull() ?: -1L
                        override fun source(): BufferedSource = Buffer().write(okPayload)
                    })
                for (value in headerValues) {
                    builder.addHeader("Content-Length", value)
                }
                builder.build()
            }
            val okRes = executeSync(okExecutor, createRequest(requestId = "cl-ok-$label", maxResponseBytes = 5L))
            assertNull(okRes.errorCode, "Stage 1 must skip invalid/conflicting Content-Length ($label)")
            assertContentEquals(okPayload, okRes.body)

            // Actual body exceeding limit -> Stage 2 rejects with observed byte count in message
            val overPayload = ByteArray(12) { 2 }
            val overExecutor = createInterceptedExecutor { chain ->
                val builder = Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(object : ResponseBody() {
                        override fun contentType() = "application/octet-stream".toMediaType()
                        override fun contentLength(): Long = -1L
                        override fun source(): BufferedSource = Buffer().write(overPayload)
                    })
                for (value in headerValues) {
                    builder.addHeader("Content-Length", value)
                }
                builder.build()
            }
            val overRes = executeSync(overExecutor, createRequest(requestId = "cl-over-$label", maxResponseBytes = 5L))
            assertEquals("maxResponseBytesExceeded", overRes.errorCode, "Stage 2 must enforce limit ($label)")
            val msg = assertNotNull(overRes.errorMessage)
            assertTrue(msg.contains("5"), "Stage 2 message must include limit ($label): $msg")
            assertTrue(
                Regex("\\b([6-9]|1[0-2])\\b").containsMatchIn(msg),
                "Stage 2 message must include observed bytes ($label): $msg"
            )
        }
    }

    @Test
    fun execute_maxResponseBytes_stage2MessageIncludesLimitAndObservedBytes() {
        val payload = ByteArray(40) { 5 }
        val unknownLengthBody = object : ResponseBody() {
            override fun contentType() = "application/octet-stream".toMediaType()
            override fun contentLength(): Long = -1L
            override fun source(): BufferedSource = Buffer().write(payload)
        }
        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(unknownLengthBody)
                .build()
        }

        val response = executeSync(executor, createRequest(requestId = "stage2-msg", maxResponseBytes = 32L))
        assertEquals("maxResponseBytesExceeded", response.errorCode)
        val msg = assertNotNull(response.errorMessage)
        assertTrue(msg.contains("32"), "Stage 2 message must include limit 32: $msg")
        assertTrue(
            Regex("\\b(3[3-9]|40)\\b").containsMatchIn(msg),
            "Stage 2 message must include observed byte count (>32): $msg"
        )
    }

    // -------------------------------------------------------------------------
    // Phase A (M3): Shared Pre-flight Validation Test Vectors
    // -------------------------------------------------------------------------

    @Test
    fun execute_preFlightValidation_rejectsAllCommonInvalidVectorsWithoutInvokingFactory() {
        val factoryCalls = AtomicInteger(0)
        val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
            factoryCalls.incrementAndGet()
            builder.build()
        })
        val executor = OkHttpTurboHttpExecutor(manager)

        fun assertRejected(label: String, request: TurboHttpRequest, forbiddenSubstrings: List<String> = emptyList()) {
            val response = executeSync(executor, request)
            assertEquals("connectionError", response.errorCode, "Expected connectionError for $label")
            val msg = assertNotNull(response.errorMessage, "Expected error message for $label")
            for (secret in forbiddenSubstrings) {
                assertFalse(msg.contains(secret), "Error message must not leak '$secret' for $label: $msg")
            }
        }

        // Empty requestId
        assertRejected("empty requestId", createRequest(requestId = ""))

        // Invalid HTTP methods (no trim, strict RFC 9110 tchar)
        for (badMethod in listOf("", " GET", "GET ", "G T", "GET\r\n", "G:T", "G(T)", "GÉ")) {
            assertRejected("method '$badMethod'", createRequest(requestId = "bad-method", method = badMethod))
        }

        // Disallowed URL schemes (including implicit ws/wss rejection)
        for (badScheme in listOf("", "ftp://example.com", "file:///etc/passwd", "ws://example.com", "wss://example.com")) {
            assertRejected("scheme '$badScheme'", createRequest(requestId = "bad-scheme", url = badScheme))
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
            assertRejected("url '$badUrl'", createRequest(requestId = "bad-url", url = badUrl))
        }

        // URL userinfo must be rejected without leaking credentials in error message
        assertRejected(
            "userinfo user:pass",
            createRequest(requestId = "userinfo-1", url = "https://user:secretpass@example.com/"),
            forbiddenSubstrings = listOf("user", "secretpass")
        )
        assertRejected(
            "userinfo user",
            createRequest(requestId = "userinfo-2", url = "https://secretuser@example.com/"),
            forbiddenSubstrings = listOf("secretuser")
        )

        // Invalid header names (strict tchar)
        for (badHeaderName in listOf("", "X Foo", "X:Foo", ":path", "X(Foo)", "X\r\n", "X-日本語")) {
            assertRejected(
                "header name '$badHeaderName'",
                createRequest(requestId = "bad-hname", headers = mapOf(badHeaderName to "ok"))
            )
        }

        // Invalid header values (printable ASCII + HTAB only)
        for (badHeaderValue in listOf("a\r\nb", "a\nb", "a\u0000b", "a\u0001b", "a\u007fb", "日本語")) {
            assertRejected(
                "header value '$badHeaderValue'",
                createRequest(requestId = "bad-hval", headers = mapOf("X-Test" to badHeaderValue))
            )
        }

        // Non-empty body for GET / HEAD
        assertRejected(
            "GET with non-empty body",
            createRequest(requestId = "get-body", method = "GET", body = byteArrayOf(1))
        )
        assertRejected(
            "HEAD with non-empty body",
            createRequest(requestId = "head-body", method = "HEAD", body = byteArrayOf(1))
        )

        assertEquals(0, factoryCalls.get(), "Pre-flight failures must never invoke client factory")
    }

    @Test
    fun execute_preFlightValidation_acceptsValidVectorsNormalizesMethodStripsFragmentAndPreservesEmptyHeaders() {
        val capturedRequests = Collections.synchronizedList(mutableListOf<okhttp3.Request>())
        val executor = createInterceptedExecutor { chain ->
            capturedRequests.add(chain.request())
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body(ByteArray(0).toResponseBody("text/plain".toMediaType()))
                .build()
        }

        // Lowercase method + fragment stripping + empty & HTAB header values + null entries skipped + empty GET body
        val res1 = executeSync(
            executor,
            createRequest(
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
        val req1 = capturedRequests[0]
        assertEquals("GET", req1.method)
        assertEquals("https://example.com/a?b=1", req1.url.toString())
        assertEquals("", req1.header("X-Empty"))
        assertEquals("a\tb", req1.header("X-Tab"))
        assertNull(req1.header("X-Null-Val"))

        // Custom tchar method + @ in path/query (not userinfo) + IPv6 literal
        val res2 = executeSync(
            executor,
            createRequest(
                requestId = "valid-2",
                url = "https://example.com/users/@alice?email=a@b.com",
                method = "CUSTOM-METHOD_1",
                body = null
            )
        )
        assertNull(res2.errorCode)
        assertEquals("CUSTOM-METHOD_1", capturedRequests[1].method)

        val res3 = executeSync(
            executor,
            createRequest(
                requestId = "valid-3",
                url = "https://[::1]:8443/path",
                method = "HEAD",
                body = ByteArray(0)
            )
        )
        assertNull(res3.errorCode)
        assertEquals("HEAD", capturedRequests[2].method)
    }

    // -------------------------------------------------------------------------
    // Phase A (M4): Response Header & statusMessage NUL / Lone Surrogate Sanitization
    // -------------------------------------------------------------------------

    @Test
    fun execute_responseHeadersAndStatusMessage_sanitizeEmbeddedNullAndLoneSurrogates() {
        val rawHeadersCtor = Headers::class.java.declaredConstructors.first { it.parameterCount == 1 }
        rawHeadersCtor.isAccessible = true
        val dirtyHeaders = rawHeadersCtor.newInstance(
            arrayOf(
                "X-Null\u0000Key",
                "val\u0000with\uD800lone\uDC00surrogate"
            )
        ) as Headers

        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK\u0000\uD800Msg")
                .headers(dirtyHeaders)
                .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val response = executeSync(executor, createRequest(requestId = "sanitize-res"))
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
    fun execute_canceledDuringOnResponse_returnsCancelUnlessMaxResponseBytesExceeded() {
        // 1. Canceled while reading buffered response body without IOException -> must return cancel, not 200 OK
        run {
            val payload = "already-buffered-body".encodeToByteArray()
            lateinit var executor: OkHttpTurboHttpExecutor
            val cancelTriggeringBody = object : ResponseBody() {
                override fun contentType() = "text/plain".toMediaType()
                override fun contentLength(): Long = payload.size.toLong()
                override fun source(): BufferedSource {
                    executor.cancel("cancel-during-onresponse")
                    return Buffer().write(payload)
                }
            }
            executor = createInterceptedExecutor { chain ->
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(cancelTriggeringBody)
                    .build()
            }

            val response = executeSync(
                executor,
                createRequest(requestId = "cancel-during-onresponse", maxResponseBytes = null)
            )
            assertEquals("cancel", response.errorCode, "Canceled call must not return 200 OK")
            assertNull(response.body)
        }

        // 2. When both canceled and maxResponseBytesExceeded occur -> maxResponseBytesExceeded takes priority
        run {
            val payload = ByteArray(64) { 1 }
            lateinit var executor: OkHttpTurboHttpExecutor
            val cancelAndExceedBody = object : ResponseBody() {
                override fun contentType() = "application/octet-stream".toMediaType()
                override fun contentLength(): Long = -1L
                override fun source(): BufferedSource {
                    executor.cancel("cancel-and-exceed")
                    return Buffer().write(payload)
                }
            }
            executor = createInterceptedExecutor { chain ->
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(cancelAndExceedBody)
                    .build()
            }

            val response = executeSync(
                executor,
                createRequest(requestId = "cancel-and-exceed", maxResponseBytes = 16L)
            )
            assertEquals(
                "maxResponseBytesExceeded",
                response.errorCode,
                "maxResponseBytesExceeded must take priority over cancel"
            )
            assertNull(response.body)
        }

        // 3. Canceled before onResponse begins -> closes response immediately without reading body source
        run {
            val sourceRead = AtomicBoolean(false)
            val bodyClosed = AtomicBoolean(false)
            lateinit var executor: OkHttpTurboHttpExecutor
            val spyBody = object : ResponseBody() {
                override fun contentType() = "text/plain".toMediaType()
                override fun contentLength(): Long = 100L
                override fun source(): BufferedSource {
                    sourceRead.set(true)
                    return Buffer().write(ByteArray(100) { 1 })
                }
                override fun close() {
                    bodyClosed.set(true)
                }
            }
            executor = createInterceptedExecutor { chain ->
                executor.cancel("cancel-before-onresponse")
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body(spyBody)
                    .build()
            }

            val response = executeSync(
                executor,
                createRequest(requestId = "cancel-before-onresponse", maxResponseBytes = 10L)
            )
            assertEquals("cancel", response.errorCode)
            assertFalse(sourceRead.get(), "Canceled call must not read response body source in onResponse")
            assertTrue(bodyClosed.get(), "Canceled call must still close response body")
        }
    }

    // -------------------------------------------------------------------------
    // Phase B (S1): Extended Connection Error Classification & Priority Order
    // -------------------------------------------------------------------------

    @Test
    fun classifyException_classifiesEofAndHttp2StreamErrorsAsConnectionError_andCancelTakesPriority() {
        val executor = OkHttpTurboHttpExecutor()
        val activeCall = createDummyCall(canceled = false)
        val canceledCall = createDummyCall(canceled = true)

        assertEquals("connectionError", executor.classifyException(activeCall, EOFException("Unexpected EOF"), false))
        assertEquals(
            "connectionError",
            executor.classifyException(activeCall, StreamResetException(ErrorCode.CANCEL), false)
        )
        assertEquals(
            "connectionError",
            executor.classifyException(activeCall, ConnectionShutdownException(), false)
        )

        // Cancel priority over timeout / SSL / connection errors
        assertEquals("cancel", executor.classifyException(canceledCall, SocketTimeoutException("read timed out"), false))
        assertEquals("cancel", executor.classifyException(canceledCall, SSLException("Handshake failed"), false))
        assertEquals("cancel", executor.classifyException(canceledCall, EOFException("EOF"), false))
    }

    // -------------------------------------------------------------------------
    // Phase B (S4): Redirect Scheme Fail-Closed (Policy 2-B) & 307/308 Body Resend
    // -------------------------------------------------------------------------

    @Test
    fun execute_followRedirectsTrue_stopsOnDisallowedSchemeAndResendsBodyOn307() {
        val receivedTargetBody = AtomicReference<String?>()
        val server = ServerSocket(0, 4, InetAddress.getLoopbackAddress())
        val serverPool = Executors.newSingleThreadExecutor()

        try {
            serverPool.execute {
                // Handle 2 sequential HTTP/1.1 requests:
                // 1) /bad-redir -> 302 Location: ftp://example.com/secret
                // 2) /redir-307 -> 307 Location: /final-307 -> 200 OK echoing received body
                repeat(3) {
                    val socket = try {
                        server.accept()
                    } catch (_: IOException) {
                        return@execute
                    }
                    socket.use { s ->
                        val reader = BufferedReader(InputStreamReader(s.getInputStream(), Charsets.ISO_8859_1))
                        val requestLine = reader.readLine() ?: return@use
                        val path = requestLine.split(' ').getOrNull(1) ?: "/"
                        var contentLength = 0
                        while (true) {
                            val line = reader.readLine() ?: break
                            if (line.isEmpty()) break
                            if (line.startsWith("Content-Length:", ignoreCase = true)) {
                                contentLength = line.substringAfter(':').trim().toIntOrNull() ?: 0
                            }
                        }
                        val bodyChars = CharArray(contentLength)
                        var readSoFar = 0
                        while (readSoFar < contentLength) {
                            val n = reader.read(bodyChars, readSoFar, contentLength - readSoFar)
                            if (n == -1) break
                            readSoFar += n
                        }
                        val bodyText = String(bodyChars, 0, readSoFar)

                        val out = s.getOutputStream()
                        val rawResponse = when (path) {
                            "/bad-redir" ->
                                "HTTP/1.1 302 Found\r\n" +
                                    "Location: ftp://example.com/secret\r\n" +
                                    "Content-Length: 4\r\n" +
                                    "Connection: close\r\n\r\n" +
                                    "stop"
                            "/redir-307" ->
                                "HTTP/1.1 307 Temporary Redirect\r\n" +
                                    "Location: /final-307\r\n" +
                                    "Content-Length: 0\r\n" +
                                    "Connection: close\r\n\r\n"
                            "/final-307" -> {
                                receivedTargetBody.set(bodyText)
                                "HTTP/1.1 200 OK\r\n" +
                                    "Content-Length: ${bodyText.length}\r\n" +
                                    "Connection: close\r\n\r\n" +
                                    bodyText
                            }
                            else ->
                                "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
                        }
                        out.write(rawResponse.toByteArray(Charsets.ISO_8859_1))
                        out.flush()
                    }
                }
            }

            val executor = OkHttpTurboHttpExecutor(OkHttpClientManager())
            val port = server.localPort

            // 1. Disallowed redirect scheme (ftp://): OkHttp3 fails closed by stopping and returning 302 (Policy 2-B)
            val badRedirRes = executeSync(
                executor,
                createRequest(
                    requestId = "okhttp-ftp-redir",
                    url = "http://127.0.0.1:$port/bad-redir",
                    method = "GET"
                )
            )
            assertNull(badRedirRes.errorCode)
            assertEquals(302L, badRedirRes.statusCode)
            assertEquals(listOf("ftp://example.com/secret"), badRedirRes.headers?.get("location"))

            // 2. 307 Temporary Redirect resends the POST request body intact to the redirect target
            val payload = "resend-307-payload"
            val redir307Res = executeSync(
                executor,
                createRequest(
                    requestId = "okhttp-307-redir",
                    url = "http://127.0.0.1:$port/redir-307",
                    method = "POST",
                    headers = mapOf("Content-Type" to "text/plain"),
                    body = payload.encodeToByteArray()
                )
            )
            assertNull(redir307Res.errorCode)
            assertEquals(200L, redir307Res.statusCode)
            assertEquals(payload, receivedTargetBody.get())
            assertEquals(payload, redir307Res.body?.decodeToString())
        } finally {
            runCatching { server.close() }
            serverPool.shutdownNow()
        }
    }

    // -------------------------------------------------------------------------
    // Must Fix (M-1): Reentrant shutdown() from Client Factory Hook
    // -------------------------------------------------------------------------

    @Test
    fun shutdown_reentrantFromClientFactory_doesNotDeadlockAndCancelsRequest() {
        // 1. Factory invokes shutdown() and returns a built client -> must not deadlock and must cancel
        run {
            val executorRef = AtomicReference<OkHttpTurboHttpExecutor>()
            val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
                executorRef.get().shutdown()
                builder.build()
            })
            val executor = OkHttpTurboHttpExecutor(manager)
            executorRef.set(executor)

            val runner = Executors.newSingleThreadExecutor()
            try {
                val resultLatch = CountDownLatch(1)
                val resultRef = AtomicReference<TurboHttpResponse>()
                val callbackCount = AtomicInteger(0)

                val future = runner.submit {
                    executor.execute(createRequest(requestId = "reentrant-factory-shutdown")) { response ->
                        callbackCount.incrementAndGet()
                        resultRef.set(response)
                        resultLatch.countDown()
                    }
                }

                future.get(5, TimeUnit.SECONDS)
                assertTrue(resultLatch.await(5, TimeUnit.SECONDS), "Callback must complete without deadlock")
                assertEquals(1, callbackCount.get())
                assertEquals("cancel", resultRef.get()?.errorCode)
                assertEquals(0, executor.activeCallCount)

                val afterShutdown = executeSync(executor, createRequest(requestId = "after-reentrant-shutdown"))
                assertEquals("cancel", afterShutdown.errorCode)
            } finally {
                runner.shutdownNow()
            }
        }

        // 2. Factory invokes shutdown() and then throws -> must not deadlock and cancel takes priority
        run {
            val executorRef = AtomicReference<OkHttpTurboHttpExecutor>()
            val manager = OkHttpClientManager(OkHttpClientFactory {
                executorRef.get().shutdown()
                throw IllegalStateException("Factory failed after triggering shutdown")
            })
            val executor = OkHttpTurboHttpExecutor(manager)
            executorRef.set(executor)

            val runner = Executors.newSingleThreadExecutor()
            try {
                val resultLatch = CountDownLatch(1)
                val resultRef = AtomicReference<TurboHttpResponse>()
                val callbackCount = AtomicInteger(0)

                val future = runner.submit {
                    executor.execute(createRequest(requestId = "reentrant-factory-shutdown-throw")) { response ->
                        callbackCount.incrementAndGet()
                        resultRef.set(response)
                        resultLatch.countDown()
                    }
                }

                future.get(5, TimeUnit.SECONDS)
                assertTrue(resultLatch.await(5, TimeUnit.SECONDS), "Callback must complete without deadlock")
                assertEquals(1, callbackCount.get())
                assertEquals("cancel", resultRef.get()?.errorCode)
                assertEquals(0, executor.activeCallCount)
            } finally {
                runner.shutdownNow()
            }
        }
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-3): Empty ByteArray POST Does Not Trigger sendTimeout
    // -------------------------------------------------------------------------

    @Test
    fun execute_postWithEmptyByteArrayBody_classifiesTimeoutAsReceiveTimeoutLikeNullBody() {
        val executor = createInterceptedExecutor { chain ->
            val request = chain.request()
            val body = assertNotNull(request.body)
            val failingSink = object : Sink {
                override fun write(source: Buffer, byteCount: Long) {
                    source.skip(byteCount)
                }

                override fun flush() {
                    throw SocketTimeoutException("timeout")
                }

                override fun timeout(): Timeout = Timeout.NONE
                override fun close() {}
            }.buffer()
            body.writeTo(failingSink)
            failingSink.flush()

            Response.Builder()
                .request(request)
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        val nullBodyRes = executeSync(
            executor,
            createRequest(requestId = "post-empty-null", method = "POST", body = null)
        )
        val emptyArrayRes = executeSync(
            executor,
            createRequest(requestId = "post-empty-array", method = "POST", body = ByteArray(0))
        )

        assertEquals("receiveTimeout", nullBodyRes.errorCode)
        assertEquals(
            "receiveTimeout",
            emptyArrayRes.errorCode,
            "Empty ByteArray(0) POST must not arm send phase and must match null body timeout classification"
        )
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-5): Valid Standard IPv4 & Alphanumeric Hosts Still Accepted
    // -------------------------------------------------------------------------

    @Test
    fun execute_preFlightValidation_acceptsStandardIpv4AndHexPrefixHostnames() {
        val executor = createInterceptedExecutor { chain ->
            Response.Builder()
                .request(chain.request())
                .protocol(Protocol.HTTP_2)
                .code(200)
                .message("OK")
                .body("ok".toByteArray().toResponseBody("text/plain".toMediaType()))
                .build()
        }

        for (validUrl in listOf(
            "https://127.0.0.1/ok",
            "https://0.0.0.0/ok",
            "https://0x-api.example.com/ok",
            "https://01.example.com/ok"
        )) {
            val res = executeSync(executor, createRequest(requestId = "valid-host-$validUrl", url = validUrl))
            assertNull(res.errorCode, "Expected valid host to pass pre-flight validation: $validUrl")
            assertEquals(200L, res.statusCode)
        }
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-7): EventListener Phase Tracking for TLS Handshake & callTimeout
    // -------------------------------------------------------------------------

    @Test
    fun execute_tlsHandshakeTimeoutAndConnectCallTimeout_classifyAsConnectionTimeoutAndPreserveHostEventListener() {
        val server = ServerSocket(0, 4, InetAddress.getLoopbackAddress())
        val acceptedSockets = Collections.synchronizedList(mutableListOf<java.net.Socket>())
        val serverPool = Executors.newSingleThreadExecutor()

        try {
            serverPool.execute {
                // Accept two TCP connections and intentionally stay silent during TLS handshake.
                repeat(2) {
                    val socket = try {
                        server.accept()
                    } catch (_: IOException) {
                        return@execute
                    }
                    acceptedSockets.add(socket)
                }
            }

            val port = server.localPort

            // 1. TLS handshake stalls until readTimeout fires SocketTimeoutException("Read timed out") ->
            // must classify as connectionTimeout rather than receiveTimeout.
            run {
                val executor = OkHttpTurboHttpExecutor(OkHttpClientManager())
                val request = TurboHttpRequest(
                    requestId = "tls-handshake-read-timeout",
                    url = "https://127.0.0.1:$port/tls-stall",
                    method = "GET",
                    headers = emptyMap(),
                    body = null,
                    connectTimeoutMs = 5000L,
                    receiveTimeoutMs = 150L,
                    sendTimeoutMs = 5000L,
                    followRedirects = true,
                    allowBadCertificates = true,
                    maxResponseBytes = null
                )
                val response = executeSync(executor, request)
                assertEquals(
                    "connectionTimeout",
                    response.errorCode,
                    "Read timeout during TLS handshake must classify as connectionTimeout (got: ${response.errorCode} / ${response.errorMessage})"
                )
            }

            // 2. Host factory sets callTimeout + custom EventListener -> callTimeout during TLS handshake
            // must classify as connectionTimeout AND host EventListener callbacks must still be invoked.
            run {
                val hostCallStartCount = AtomicInteger(0)
                val hostCallFailedCount = AtomicInteger(0)
                val hostListener = object : EventListener() {
                    override fun callStart(call: Call) {
                        hostCallStartCount.incrementAndGet()
                    }

                    override fun callFailed(call: Call, ioe: IOException) {
                        hostCallFailedCount.incrementAndGet()
                    }
                }
                val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
                    builder
                        .callTimeout(150, TimeUnit.MILLISECONDS)
                        .eventListener(hostListener)
                        .build()
                })
                val executor = OkHttpTurboHttpExecutor(manager)
                val request = TurboHttpRequest(
                    requestId = "tls-handshake-call-timeout",
                    url = "https://127.0.0.1:$port/tls-call-timeout",
                    method = "GET",
                    headers = emptyMap(),
                    body = null,
                    connectTimeoutMs = 5000L,
                    receiveTimeoutMs = 5000L,
                    sendTimeoutMs = 5000L,
                    followRedirects = true,
                    allowBadCertificates = true,
                    maxResponseBytes = null
                )
                val response = executeSync(executor, request)
                assertEquals(
                    "connectionTimeout",
                    response.errorCode,
                    "callTimeout firing during TLS handshake must classify as connectionTimeout (got: ${response.errorCode} / ${response.errorMessage})"
                )
                assertEquals(1, hostCallStartCount.get(), "Host EventListener.callStart must be preserved")
                assertEquals(1, hostCallFailedCount.get(), "Host EventListener.callFailed must be preserved")
            }
        } finally {
            synchronized(acceptedSockets) {
                for (socket in acceptedSockets) {
                    runCatching { socket.close() }
                }
            }
            runCatching { server.close() }
            serverPool.shutdownNow()
        }
    }
}
