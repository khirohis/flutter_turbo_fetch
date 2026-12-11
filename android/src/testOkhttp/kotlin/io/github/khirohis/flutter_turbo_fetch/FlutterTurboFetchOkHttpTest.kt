package io.github.khirohis.flutter_turbo_fetch

import okhttp3.CertificatePinner
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import java.lang.reflect.Modifier
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.test.AfterTest
import kotlin.test.BeforeTest
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

internal class FlutterTurboFetchOkHttpTest {
    @BeforeTest
    fun setUp() {
        OkHttpClientManager.resetSharedForTesting()
    }

    @AfterTest
    fun tearDown() {
        OkHttpClientManager.resetSharedForTesting()
    }

    private fun createRequest(requestId: String = "factory-req"): TurboHttpRequest {
        return TurboHttpRequest(
            requestId = requestId,
            url = "https://example.com/api",
            method = "GET",
            headers = emptyMap(),
            body = null,
            connectTimeoutMs = 5000L,
            receiveTimeoutMs = 5000L,
            sendTimeoutMs = 5000L,
            followRedirects = true,
            allowBadCertificates = false,
            maxResponseBytes = null
        )
    }

    private fun executeSync(
        executor: OkHttpTurboHttpExecutor,
        request: TurboHttpRequest
    ): TurboHttpResponse {
        val latch = CountDownLatch(1)
        val resultRef = AtomicReference<TurboHttpResponse>()
        executor.execute(request) { response ->
            resultRef.set(response)
            latch.countDown()
        }
        assertTrue(latch.await(5, TimeUnit.SECONDS), "Timed out waiting for request execution")
        return assertNotNull(resultRef.get())
    }

    @Test
    fun publicApi_exposesJvmStaticSetterAndSamFactoryForJavaInteroperability() {
        val setter = FlutterTurboFetchOkHttp::class.java.getMethod(
            "setClientFactory",
            OkHttpClientFactory::class.java
        )
        assertTrue(Modifier.isStatic(setter.modifiers), "setClientFactory must be @JvmStatic for Java callers")
        assertTrue(Modifier.isPublic(setter.modifiers), "setClientFactory must be public")

        val factoryType = OkHttpClientFactory::class.java
        assertTrue(factoryType.isInterface, "OkHttpClientFactory must be an interface")
        assertTrue(Modifier.isPublic(factoryType.modifiers), "OkHttpClientFactory must be public")
        val abstractMethods = factoryType.methods.filter { Modifier.isAbstract(it.modifiers) }
        assertEquals(1, abstractMethods.size, "OkHttpClientFactory must be a SAM interface for Java lambdas")
        assertEquals("create", abstractMethods.single().name)
    }

    @Test
    fun setClientFactory_isDeferredUntilFirstRequestAndPropagatesCustomizationToDerivedClients() {
        val factoryCalls = AtomicInteger(0)
        val interceptedCalls = AtomicInteger(0)
        val customPinner = CertificatePinner.Builder()
            .add("example.com", "sha256/AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=")
            .build()

        FlutterTurboFetchOkHttp.setClientFactory { defaultBuilder ->
            factoryCalls.incrementAndGet()
            defaultBuilder
                .certificatePinner(customPinner)
                .addInterceptor { chain ->
                    interceptedCalls.incrementAndGet()
                    Response.Builder()
                        .request(chain.request())
                        .protocol(Protocol.HTTP_2)
                        .code(200)
                        .message("OK")
                        .body("from-factory".toByteArray().toResponseBody("text/plain".toMediaType()))
                        .build()
                }
                .build()
        }

        // Neither FlutterTurboFetchPlugin construction nor executor.ensureReady() triggers client creation.
        val plugin = FlutterTurboFetchPlugin()
        assertNotNull(plugin)
        val executor = OkHttpTurboHttpExecutor()
        executor.ensureReady(null)
        assertEquals(0, factoryCalls.get(), "Factory must not be invoked during registration, plugin init, or attach")

        val request = createRequest("req-1")
        val response = executeSync(executor, request)
        assertNull(response.errorCode)
        assertEquals(200L, response.statusCode)
        assertEquals("from-factory", response.body?.decodeToString())
        assertEquals(1, factoryCalls.get(), "Factory must be invoked lazily on first request")
        assertEquals(1, interceptedCalls.get())

        val baseClient = OkHttpClientManager.shared.ensureClient()
        assertEquals(64, baseClient.dispatcher.maxRequests)
        assertEquals(32, baseClient.dispatcher.maxRequestsPerHost)
        assertEquals(listOf(Protocol.HTTP_2, Protocol.HTTP_1_1), baseClient.protocols)

        // Per-request derived clients must inherit custom TLS/pinner settings and share the pool/dispatcher.
        val derivedClient = OkHttpClientManager.shared.acquireClient(request)
        assertEquals(customPinner.pins, derivedClient.certificatePinner.pins)
        assertEquals(baseClient.certificatePinner, derivedClient.certificatePinner)
        assertSame(baseClient.connectionPool, derivedClient.connectionPool)
        assertSame(baseClient.dispatcher, derivedClient.dispatcher)

        // Subsequent requests reuse the single initialized client without invoking the factory again.
        val secondResponse = executeSync(executor, createRequest("req-2"))
        assertNull(secondResponse.errorCode)
        assertEquals(1, factoryCalls.get())
        assertEquals(2, interceptedCalls.get())
    }

    @Test
    fun setClientFactory_allowsReturningExistingSharedClientAndSurvivesEngineDetach() {
        val hostSharedClient = OkHttpClient.Builder()
            .addInterceptor { chain ->
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body("shared".toByteArray().toResponseBody("text/plain".toMediaType()))
                    .build()
            }
            .build()

        FlutterTurboFetchOkHttp.setClientFactory { hostSharedClient }

        val firstExecutor = OkHttpTurboHttpExecutor()
        val firstRequest = createRequest("engine-1-req")
        val firstResponse = executeSync(firstExecutor, firstRequest)
        assertNull(firstResponse.errorCode)
        assertEquals("shared", firstResponse.body?.decodeToString())
        assertSame(hostSharedClient, OkHttpClientManager.shared.ensureClient())

        // Derived clients must share the host-provided ConnectionPool and Dispatcher.
        val derivedClient = OkHttpClientManager.shared.acquireClient(firstRequest)
        assertSame(hostSharedClient.connectionPool, derivedClient.connectionPool)
        assertSame(hostSharedClient.dispatcher, derivedClient.dispatcher)

        // Engine detach cancels in-flight calls on that executor without shutting down the shared client.
        firstExecutor.shutdown()
        assertFalse(
            hostSharedClient.dispatcher.executorService.isShutdown,
            "Host-shared OkHttpClient dispatcher must not be shut down on engine detach"
        )

        val secondExecutor = OkHttpTurboHttpExecutor()
        val secondResponse = executeSync(secondExecutor, createRequest("engine-2-req"))
        assertNull(secondResponse.errorCode)
        assertEquals(200L, secondResponse.statusCode)
        assertSame(hostSharedClient, OkHttpClientManager.shared.ensureClient())
    }

    @Test
    fun setClientFactory_beforeInitialization_allowsOverwrite() {
        val firstFactoryCalls = AtomicInteger(0)
        val secondFactoryCalls = AtomicInteger(0)
        val replacementClient = OkHttpClient.Builder().build()

        FlutterTurboFetchOkHttp.setClientFactory { builder ->
            firstFactoryCalls.incrementAndGet()
            builder.build()
        }
        FlutterTurboFetchOkHttp.setClientFactory {
            secondFactoryCalls.incrementAndGet()
            replacementClient
        }

        val initializedClient = OkHttpClientManager.shared.ensureClient()
        assertSame(replacementClient, initializedClient)
        assertEquals(0, firstFactoryCalls.get())
        assertEquals(1, secondFactoryCalls.get())
    }

    @Test
    fun setClientFactory_beforeInitialization_nullRestoresDefaultFactory() {
        val customFactoryCalls = AtomicInteger(0)

        FlutterTurboFetchOkHttp.setClientFactory { builder ->
            customFactoryCalls.incrementAndGet()
            builder.build()
        }
        FlutterTurboFetchOkHttp.setClientFactory(null)

        val defaultClient = OkHttpClientManager.shared.ensureClient()
        assertEquals(0, customFactoryCalls.get())
        assertEquals(64, defaultClient.dispatcher.maxRequests)
        assertEquals(32, defaultClient.dispatcher.maxRequestsPerHost)
        assertEquals(listOf(Protocol.HTTP_2, Protocol.HTTP_1_1), defaultClient.protocols)
    }

    @Test
    fun setClientFactory_afterClientInitialized_throwsIllegalStateExceptionAndPreservesExistingClient() {
        val initialClient = OkHttpClient.Builder().build()
        FlutterTurboFetchOkHttp.setClientFactory { initialClient }

        assertSame(initialClient, OkHttpClientManager.shared.ensureClient())

        assertFailsWith<IllegalStateException> {
            FlutterTurboFetchOkHttp.setClientFactory { builder -> builder.build() }
        }
        assertFailsWith<IllegalStateException> {
            FlutterTurboFetchOkHttp.setClientFactory(null)
        }
        assertSame(initialClient, OkHttpClientManager.shared.ensureClient())
    }

    @Test
    fun setClientFactory_afterFactoryThrows_remainsUninitializedAndAllowsReplacement() {
        FlutterTurboFetchOkHttp.setClientFactory {
            throw IllegalStateException("Keystore temporarily unavailable")
        }

        val executor = OkHttpTurboHttpExecutor()
        val failedResponse = executeSync(executor, createRequest("failing-init"))
        assertEquals("unknown", failedResponse.errorCode)
        assertFalse(OkHttpClientManager.shared.isInitialized)

        val replacementClient = OkHttpClient.Builder()
            .addInterceptor { chain ->
                Response.Builder()
                    .request(chain.request())
                    .protocol(Protocol.HTTP_2)
                    .code(200)
                    .message("OK")
                    .body("recovered".toByteArray().toResponseBody("text/plain".toMediaType()))
                    .build()
            }
            .build()

        // Because the previous factory failed, the client is still uninitialized and can be configured.
        FlutterTurboFetchOkHttp.setClientFactory { replacementClient }

        val recoveredResponse = executeSync(executor, createRequest("recovered-req"))
        assertNull(recoveredResponse.errorCode)
        assertEquals(200L, recoveredResponse.statusCode)
        assertEquals("recovered", recoveredResponse.body?.decodeToString())
        assertSame(replacementClient, OkHttpClientManager.shared.ensureClient())
    }
}
