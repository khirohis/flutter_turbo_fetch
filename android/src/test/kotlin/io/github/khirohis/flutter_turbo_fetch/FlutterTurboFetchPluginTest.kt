package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import io.flutter.embedding.engine.plugins.FlutterPlugin
import io.flutter.plugin.common.BinaryMessenger
import org.mockito.Mockito
import java.nio.ByteBuffer
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

internal class FlutterTurboFetchPluginTest {
    private fun createRequest(
        requestId: String = "req-1"
    ): TurboHttpRequest {
        return TurboHttpRequest(
            requestId = requestId,
            url = "https://example.com/data",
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

    @Test
    fun pluginInstance_canBeCreated() {
        val plugin = FlutterTurboFetchPlugin()
        assertNotNull(plugin)
    }

    @Test
    fun executeRequest_andCancelRequest_delegateToExecutor_andInvokeCallbackExactlyOnce() {
        val capturedRequest = AtomicReference<TurboHttpRequest?>()
        val capturedOnResult = AtomicReference<(TurboHttpResponse) -> Unit>()
        val canceledRequestId = AtomicReference<String?>()

        val fakeExecutor = object : TurboHttpExecutor {
            override fun ensureReady(context: Context?) {}

            override fun execute(
                request: TurboHttpRequest,
                onResult: (TurboHttpResponse) -> Unit
            ) {
                capturedRequest.set(request)
                capturedOnResult.set(onResult)
            }

            override fun cancel(requestId: String) {
                canceledRequestId.set(requestId)
            }

            override fun shutdown() {}
        }

        val plugin = FlutterTurboFetchPlugin(executor = fakeExecutor)
        val receivedResponse = AtomicReference<TurboHttpResponse?>()
        val callbackCount = AtomicInteger(0)

        val request = createRequest(requestId = "req-cancel-test")
        plugin.executeRequest(request) { result ->
            callbackCount.incrementAndGet()
            receivedResponse.set(result.getOrNull())
        }

        assertEquals("req-cancel-test", capturedRequest.get()?.requestId)
        assertNull(receivedResponse.get())
        assertEquals(0, callbackCount.get())

        // cancelRequest delegates to executor.cancel(requestId)
        plugin.cancelRequest("req-cancel-test")
        assertEquals("req-cancel-test", canceledRequestId.get())

        // When executor finishes and invokes onResult, callback receives the response exactly once
        val expectedResponse = TurboHttpResponse(errorCode = "cancel", errorMessage = "Canceled")
        capturedOnResult.get().invoke(expectedResponse)
        assertEquals("cancel", receivedResponse.get()?.errorCode)
        assertEquals(1, callbackCount.get(), "Plugin callback must be invoked exactly once")
    }

    @Test
    fun engineLifecycle_attachedAndDetached_delegatesToExecutorLifecycle() {
        var ensureReadyCalled = false
        var capturedContext: Context? = null
        var shutdownCalled = false

        val fakeExecutor = object : TurboHttpExecutor {
            override fun ensureReady(context: Context?) {
                ensureReadyCalled = true
                capturedContext = context
            }

            override fun execute(
                request: TurboHttpRequest,
                onResult: (TurboHttpResponse) -> Unit
            ) {}

            override fun cancel(requestId: String) {}

            override fun shutdown() {
                shutdownCalled = true
            }
        }

        val fakeMessenger = object : BinaryMessenger {
            val handlers = mutableMapOf<String, BinaryMessenger.BinaryMessageHandler?>()

            override fun send(channel: String, message: ByteBuffer?) {}
            override fun send(channel: String, message: ByteBuffer?, callback: BinaryMessenger.BinaryReply?) {}
            override fun setMessageHandler(channel: String, handler: BinaryMessenger.BinaryMessageHandler?) {
                handlers[channel] = handler
            }
            override fun makeBackgroundTaskQueue(options: BinaryMessenger.TaskQueueOptions?): BinaryMessenger.TaskQueue? = null
        }

        val mockContext = Mockito.mock(Context::class.java)
        val constructor = FlutterPlugin.FlutterPluginBinding::class.java.declaredConstructors[0]
        constructor.isAccessible = true
        val args = arrayOfNulls<Any>(constructor.parameterCount)
        val contextIndex = constructor.parameterTypes.indexOfFirst { it == Context::class.java }
        if (contextIndex != -1) {
            args[contextIndex] = mockContext
        }
        val messengerIndex = constructor.parameterTypes.indexOfFirst { it == BinaryMessenger::class.java }
        if (messengerIndex != -1) {
            args[messengerIndex] = fakeMessenger
        }
        val binding = constructor.newInstance(*args) as FlutterPlugin.FlutterPluginBinding

        val plugin = FlutterTurboFetchPlugin(executor = fakeExecutor)

        // onAttachedToEngine passes applicationContext to ensureReady and sets up Pigeon channel
        plugin.onAttachedToEngine(binding)
        assertTrue(ensureReadyCalled, "ensureReady must be invoked on engine attach")
        assertSame(mockContext, capturedContext, "applicationContext must be passed to ensureReady")
        assertTrue(fakeMessenger.handlers.containsKey("dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest"))
        assertNotNull(fakeMessenger.handlers["dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest"])

        // onDetachedFromEngine shuts down executor and cleans up Pigeon channel
        plugin.onDetachedFromEngine(binding)
        assertTrue(shutdownCalled, "shutdown must be invoked on engine detach")
        assertNull(fakeMessenger.handlers["dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest"])
    }

    @Test
    fun engineLifecycle_reattachAfterDetach_replacesShutdownExecutorWithFreshActiveExecutor() {
        val fakeMessenger = object : BinaryMessenger {
            val handlers = mutableMapOf<String, BinaryMessenger.BinaryMessageHandler?>()

            override fun send(channel: String, message: ByteBuffer?) {}
            override fun send(channel: String, message: ByteBuffer?, callback: BinaryMessenger.BinaryReply?) {}
            override fun setMessageHandler(channel: String, handler: BinaryMessenger.BinaryMessageHandler?) {
                handlers[channel] = handler
            }
            override fun makeBackgroundTaskQueue(options: BinaryMessenger.TaskQueueOptions?): BinaryMessenger.TaskQueue? = null
        }

        val mockContext = Mockito.mock(Context::class.java)
        val constructor = FlutterPlugin.FlutterPluginBinding::class.java.declaredConstructors[0]
        constructor.isAccessible = true
        val args = arrayOfNulls<Any>(constructor.parameterCount)
        val contextIndex = constructor.parameterTypes.indexOfFirst { it == Context::class.java }
        if (contextIndex != -1) {
            args[contextIndex] = mockContext
        }
        val messengerIndex = constructor.parameterTypes.indexOfFirst { it == BinaryMessenger::class.java }
        if (messengerIndex != -1) {
            args[messengerIndex] = fakeMessenger
        }
        val binding = constructor.newInstance(*args) as FlutterPlugin.FlutterPluginBinding

        val plugin = FlutterTurboFetchPlugin()

        fun executeInvalidRequestSync(requestId: String): TurboHttpResponse {
            val responseRef = AtomicReference<TurboHttpResponse?>()
            val invalidRequest = TurboHttpRequest(
                requestId = requestId,
                url = "ftp://example.com/disallowed",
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
            plugin.executeRequest(invalidRequest) { result ->
                responseRef.set(result.getOrNull())
            }
            return assertNotNull(responseRef.get())
        }

        // First attach: active executor runs pre-flight validation -> connectionError
        plugin.onAttachedToEngine(binding)
        assertEquals("connectionError", executeInvalidRequestSync("attach-1").errorCode)

        // Detach: executor transitions to irreversible shutdown -> cancel precedes validation
        plugin.onDetachedFromEngine(binding)
        assertEquals("cancel", executeInvalidRequestSync("after-detach-1").errorCode)

        // Re-attach same plugin instance: must swap to a fresh active executor
        plugin.onAttachedToEngine(binding)
        assertNotNull(fakeMessenger.handlers["dev.flutter.pigeon.flutter_turbo_fetch.TurboFetchHostApi.executeRequest"])
        assertEquals("connectionError", executeInvalidRequestSync("attach-2").errorCode)

        // Second detach shuts down the newly created executor as well
        plugin.onDetachedFromEngine(binding)
        assertEquals("cancel", executeInvalidRequestSync("after-detach-2").errorCode)
    }
}
