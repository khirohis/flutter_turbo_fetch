package io.github.khirohis.flutter_turbo_fetch

import android.os.Handler
import android.os.Looper
import io.flutter.embedding.engine.plugins.FlutterPlugin

/**
 * Flutter plugin interface layer bridging Pigeon HostApi and main-thread callback dispatch.
 *
 * Each [TurboHttpExecutor] is irreversible once shut down on engine detach. If the same plugin
 * instance is re-attached, a fresh executor is created while retaining the process-lifetime
 * shared client/engine manager.
 */
class FlutterTurboFetchPlugin internal constructor(
    private val executorFactory: () -> TurboHttpExecutor,
    initialExecutor: TurboHttpExecutor? = null
) : FlutterPlugin,
    TurboFetchHostApi {

    constructor() : this(::createDefaultTurboHttpExecutor, null)

    internal constructor(executor: TurboHttpExecutor) : this({ executor }, executor)

    private val lifecycleLock = Any()

    @Volatile
    private var executor: TurboHttpExecutor = initialExecutor ?: executorFactory()

    @Volatile
    private var executorShutdown: Boolean = false

    private val mainHandler = Handler(Looper.getMainLooper())

    private fun postToMain(action: () -> Unit) {
        if (Looper.myLooper() == Looper.getMainLooper()) {
            action()
        } else {
            mainHandler.post(action)
        }
    }

    override fun onAttachedToEngine(flutterPluginBinding: FlutterPlugin.FlutterPluginBinding) {
        val activeExecutor = synchronized(lifecycleLock) {
            if (executorShutdown) {
                executor = executorFactory()
                executorShutdown = false
            }
            executor
        }
        activeExecutor.ensureReady(flutterPluginBinding.applicationContext)
        TurboFetchHostApi.setUp(flutterPluginBinding.binaryMessenger, this)
    }

    override fun onDetachedFromEngine(binding: FlutterPlugin.FlutterPluginBinding) {
        TurboFetchHostApi.setUp(binding.binaryMessenger, null)
        val executorToShutdown = synchronized(lifecycleLock) {
            executorShutdown = true
            executor
        }
        executorToShutdown.shutdown()
    }

    override fun executeRequest(
        request: TurboHttpRequest,
        callback: (Result<TurboHttpResponse>) -> Unit
    ) {
        executor.execute(
            request = request,
            onResult = { response ->
                postToMain {
                    callback(Result.success(response))
                }
            }
        )
    }

    override fun cancelRequest(requestId: String) {
        executor.cancel(requestId)
    }
}
