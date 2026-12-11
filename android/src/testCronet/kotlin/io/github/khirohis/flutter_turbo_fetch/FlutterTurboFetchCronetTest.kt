package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import org.chromium.net.CronetEngine
import org.mockito.Mockito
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
import kotlin.test.assertNotSame
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

internal class FlutterTurboFetchCronetTest {
    @BeforeTest
    fun setUp() {
        CronetClientManager.resetSharedForTesting()
    }

    @AfterTest
    fun tearDown() {
        CronetClientManager.resetSharedForTesting()
    }

    private fun stubSuccessResponse(engine: FakeCronetEngine, bodyText: String) {
        val info = FakeUrlResponseInfo(statusCode = 200, statusText = "OK")
        val bytes = bodyText.encodeToByteArray()
        engine.onBuildRequest = { req ->
            var sent = false
            req.onStart = { req.callback.onResponseStarted(req, info) }
            req.onRead = { _, buffer ->
                if (!sent) {
                    sent = true
                    buffer.put(bytes)
                    req.callback.onReadCompleted(req, info, buffer)
                } else {
                    req.done = true
                    req.callback.onSucceeded(req, info)
                }
            }
        }
    }

    private fun runAndAwait(
        executor: CronetTurboHttpExecutor,
        request: TurboHttpRequest
    ): TurboHttpResponse {
        val latch = CountDownLatch(1)
        val responseRef = AtomicReference<TurboHttpResponse?>()
        val callCount = AtomicInteger(0)
        executor.execute(request) { response ->
            callCount.incrementAndGet()
            responseRef.set(response)
            latch.countDown()
        }
        assertTrue(latch.await(5, TimeUnit.SECONDS), "Timed out waiting for Cronet request completion")
        assertEquals(1, callCount.get(), "Callback must be invoked exactly once")
        return assertNotNull(responseRef.get())
    }

    @Test
    fun publicApi_exposesJvmStaticSetterAndSamFactoryForJavaInteroperability() {
        val setter = FlutterTurboFetchCronet::class.java.getMethod(
            "setEngineFactory",
            CronetEngineFactory::class.java
        )
        assertTrue(Modifier.isStatic(setter.modifiers), "setEngineFactory must be @JvmStatic for Java callers")
        assertTrue(Modifier.isPublic(setter.modifiers), "setEngineFactory must be public")

        val factoryType = CronetEngineFactory::class.java
        assertTrue(factoryType.isInterface, "CronetEngineFactory must be an interface")
        assertTrue(Modifier.isPublic(factoryType.modifiers), "CronetEngineFactory must be public")
        val abstractMethods = factoryType.methods.filter { Modifier.isAbstract(it.modifiers) }
        assertEquals(1, abstractMethods.size, "CronetEngineFactory must be a SAM interface for Java lambdas")
        assertEquals("create", abstractMethods.single().name)
    }

    @Test
    fun setEngineFactory_isDeferredThroughPluginCreationAndRunsOnBackgroundThreadWithDefaultBuilder() {
        val factoryCalls = AtomicInteger(0)
        val createdEngine = FakeCronetEngine()
        stubSuccessResponse(createdEngine, "from-cronet-factory")
        val mockBuilder = createMockCronetBuilder { createdEngine }
        val capturedBuilder = AtomicReference<CronetEngine.Builder?>()
        val factoryThreadRef = AtomicReference<Thread?>()

        CronetClientManager.shared.setRawBuilderProviderForTesting { mockBuilder }
        FlutterTurboFetchCronet.setEngineFactory { defaultBuilder ->
            factoryCalls.incrementAndGet()
            capturedBuilder.set(defaultBuilder)
            factoryThreadRef.set(Thread.currentThread())
            defaultBuilder
                .enableQuic(true)
                .build()
        }

        // Neither FlutterTurboFetchPlugin construction nor executor.ensureReady() triggers engine creation.
        val plugin = FlutterTurboFetchPlugin()
        assertNotNull(plugin)
        val executor = CronetTurboHttpExecutor(
            timerScheduler = ManualTimerScheduler()
        )
        try {
            executor.ensureReady(Mockito.mock(Context::class.java))
            assertEquals(0, factoryCalls.get(), "Factory must not be invoked during registration, plugin init, or attach")
            assertFalse(CronetClientManager.shared.isInitialized)

            val callerThread = Thread.currentThread()
            val response = runAndAwait(executor, createCronetRequest(requestId = "cronet-req-1"))
            assertNull(response.errorCode)
            assertEquals(200L, response.statusCode)
            assertEquals("from-cronet-factory", response.body?.decodeToString())
            assertEquals(1, factoryCalls.get(), "Factory must be invoked lazily on first request")
            assertSame(mockBuilder, capturedBuilder.get())
            assertNotSame(
                callerThread,
                factoryThreadRef.get(),
                "CronetEngineFactory must be invoked on a background worker thread, not the caller thread"
            )

            // Verify defaults are applied before host factory overrides and build().
            val inOrder = Mockito.inOrder(mockBuilder)
            inOrder.verify(mockBuilder).enableHttp2(true)
            inOrder.verify(mockBuilder).enableQuic(false)
            inOrder.verify(mockBuilder).enableQuic(true)
            inOrder.verify(mockBuilder).build()
            assertSame(createdEngine, CronetClientManager.shared.tryAcquireIfInitialized())

            // Subsequent requests reuse the single initialized engine without invoking the factory again.
            val secondResponse = runAndAwait(executor, createCronetRequest(requestId = "cronet-req-2"))
            assertNull(secondResponse.errorCode)
            assertEquals("from-cronet-factory", secondResponse.body?.decodeToString())
            assertEquals(1, factoryCalls.get())
            assertEquals(2, createdEngine.createdRequests.size)
        } finally {
            executor.shutdown()
        }
    }

    @Test
    fun setEngineFactory_allowsReturningExistingSharedEngineAndSurvivesEngineDetach() {
        val hostSharedEngine = FakeCronetEngine()
        stubSuccessResponse(hostSharedEngine, "shared-cronet")
        CronetClientManager.shared.setRawBuilderProviderForTesting { createMockCronetBuilder() }

        FlutterTurboFetchCronet.setEngineFactory { hostSharedEngine }

        val firstExecutor = CronetTurboHttpExecutor(
            callbackExecutor = DirectExecutor(),
            timerScheduler = ManualTimerScheduler()
        )
        firstExecutor.ensureReady(Mockito.mock(Context::class.java))

        val firstResponse = runAndAwait(firstExecutor, createCronetRequest(requestId = "engine-1-req"))
        assertNull(firstResponse.errorCode)
        assertEquals("shared-cronet", firstResponse.body?.decodeToString())
        assertSame(hostSharedEngine, CronetClientManager.shared.tryAcquireIfInitialized())

        // Engine detach must not shut down the host-shared CronetEngine.
        firstExecutor.shutdown()
        assertEquals(0, hostSharedEngine.shutdownCount, "Host-shared CronetEngine must not be shut down on engine detach")

        val secondExecutor = CronetTurboHttpExecutor(
            callbackExecutor = DirectExecutor(),
            timerScheduler = ManualTimerScheduler()
        )
        secondExecutor.ensureReady(Mockito.mock(Context::class.java))
        val secondResponse = runAndAwait(secondExecutor, createCronetRequest(requestId = "engine-2-req"))
        assertNull(secondResponse.errorCode)
        assertEquals(200L, secondResponse.statusCode)
        assertEquals("shared-cronet", secondResponse.body?.decodeToString())
        assertSame(hostSharedEngine, CronetClientManager.shared.tryAcquireIfInitialized())
    }

    @Test
    fun setEngineFactory_beforeInitialization_allowsOverwrite() {
        val firstCalls = AtomicInteger(0)
        val secondCalls = AtomicInteger(0)
        val replacementEngine = FakeCronetEngine()

        CronetClientManager.shared.setRawBuilderProviderForTesting { createMockCronetBuilder() }
        CronetClientManager.shared.ensureReady(Mockito.mock(Context::class.java))

        FlutterTurboFetchCronet.setEngineFactory { builder ->
            firstCalls.incrementAndGet()
            builder.build()
        }
        FlutterTurboFetchCronet.setEngineFactory {
            secondCalls.incrementAndGet()
            replacementEngine
        }

        val initializedEngine = CronetClientManager.shared.acquireEngine()
        assertSame(replacementEngine, initializedEngine)
        assertEquals(0, firstCalls.get())
        assertEquals(1, secondCalls.get())
    }

    @Test
    fun setEngineFactory_beforeInitialization_nullRestoresDefaultFactory() {
        val customCalls = AtomicInteger(0)
        val defaultEngine = FakeCronetEngine()
        val mockBuilder = createMockCronetBuilder { defaultEngine }

        CronetClientManager.shared.setRawBuilderProviderForTesting { mockBuilder }
        CronetClientManager.shared.ensureReady(Mockito.mock(Context::class.java))

        FlutterTurboFetchCronet.setEngineFactory { builder ->
            customCalls.incrementAndGet()
            builder.build()
        }
        FlutterTurboFetchCronet.setEngineFactory(null)

        val acquired = CronetClientManager.shared.acquireEngine()
        assertEquals(0, customCalls.get())
        assertSame(defaultEngine, acquired)
        Mockito.verify(mockBuilder).enableHttp2(true)
        Mockito.verify(mockBuilder).enableQuic(false)
    }

    @Test
    fun setEngineFactory_afterEngineInitialized_throwsIllegalStateExceptionAndPreservesExistingEngine() {
        val initialEngine = FakeCronetEngine()
        CronetClientManager.shared.setRawBuilderProviderForTesting { createMockCronetBuilder() }
        CronetClientManager.shared.ensureReady(Mockito.mock(Context::class.java))
        FlutterTurboFetchCronet.setEngineFactory { initialEngine }

        assertSame(initialEngine, CronetClientManager.shared.acquireEngine())

        assertFailsWith<IllegalStateException> {
            FlutterTurboFetchCronet.setEngineFactory { builder -> builder.build() }
        }
        assertFailsWith<IllegalStateException> {
            FlutterTurboFetchCronet.setEngineFactory(null)
        }
        assertSame(initialEngine, CronetClientManager.shared.acquireEngine())
    }

    @Test
    fun setEngineFactory_afterFactoryThrows_remainsUninitializedAndAllowsReplacement() {
        CronetClientManager.shared.setRawBuilderProviderForTesting { createMockCronetBuilder() }
        FlutterTurboFetchCronet.setEngineFactory {
            throw IllegalStateException("Cronet provider temporarily unavailable")
        }

        val executor = CronetTurboHttpExecutor(
            callbackExecutor = DirectExecutor(),
            timerScheduler = ManualTimerScheduler()
        )
        executor.ensureReady(Mockito.mock(Context::class.java))

        val failedResponse = runAndAwait(executor, createCronetRequest(requestId = "failing-init"))
        assertEquals("unknown", failedResponse.errorCode)
        assertFalse(CronetClientManager.shared.isInitialized)

        val replacementEngine = FakeCronetEngine()
        stubSuccessResponse(replacementEngine, "recovered-cronet")
        FlutterTurboFetchCronet.setEngineFactory { replacementEngine }

        val recoveredResponse = runAndAwait(executor, createCronetRequest(requestId = "recovered-req"))
        assertNull(recoveredResponse.errorCode)
        assertEquals(200L, recoveredResponse.statusCode)
        assertEquals("recovered-cronet", recoveredResponse.body?.decodeToString())
        assertSame(replacementEngine, CronetClientManager.shared.tryAcquireIfInitialized())
    }
}
