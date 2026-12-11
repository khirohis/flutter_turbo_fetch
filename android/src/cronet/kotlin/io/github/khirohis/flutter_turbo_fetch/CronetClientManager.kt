package io.github.khirohis.flutter_turbo_fetch

import android.content.Context
import org.chromium.net.CronetEngine

/**
 * Lazily initialized, process-lifetime [CronetEngine] manager supporting optional host-provided
 * factory customization.
 *
 * The engine is created once on the first request (on a background thread invoked by
 * [CronetTurboHttpExecutor]) and retained for the lifetime of the process without calling
 * [CronetEngine.shutdown] on Flutter engine detach, allowing host apps to safely share an existing
 * [CronetEngine] instance.
 */
internal class CronetClientManager(
    private val defaultRawBuilderProvider: (Context) -> CronetEngine.Builder = ::createRawBuilder
) {
    @Volatile
    private var appContext: Context? = null

    @Volatile
    private var engine: CronetEngine? = null

    private var customFactory: CronetEngineFactory? = null

    private var rawBuilderProviderOverride: ((Context) -> CronetEngine.Builder)? = null

    internal val isInitialized: Boolean
        get() = engine != null

    fun ensureReady(context: Context?) {
        if (context != null) {
            appContext = context.applicationContext ?: context
        }
    }

    @Synchronized
    fun setEngineFactory(factory: CronetEngineFactory?) {
        if (engine != null) {
            throw IllegalStateException(
                "CronetEngine has already been initialized. " +
                    "Call FlutterTurboFetchCronet.setEngineFactory() in Application.onCreate() before the first request."
            )
        }
        customFactory = factory
    }

    fun tryAcquireIfInitialized(): CronetEngine? = engine

    fun acquireEngine(): CronetEngine {
        engine?.let { return it }

        synchronized(this) {
            engine?.let { return it }

            val ctx = appContext
                ?: throw IllegalStateException("CronetClientManager is not initialized with a Context.")

            val rawBuilder = (rawBuilderProviderOverride ?: defaultRawBuilderProvider).invoke(ctx)
            val configuredBuilder = configureDefaultBuilder(rawBuilder)
            val activeFactory = customFactory ?: defaultEngineFactory
            val created = activeFactory.create(configuredBuilder)
            engine = created
            return created
        }
    }

    @Synchronized
    internal fun setRawBuilderProviderForTesting(provider: ((Context) -> CronetEngine.Builder)?) {
        rawBuilderProviderOverride = provider
    }

    @Synchronized
    internal fun resetForTesting() {
        engine = null
        customFactory = null
        appContext = null
        rawBuilderProviderOverride = null
    }

    companion object {
        private val defaultEngineFactory = CronetEngineFactory { defaultBuilder ->
            defaultBuilder.build()
        }

        internal val shared: CronetClientManager = CronetClientManager()

        internal fun resetSharedForTesting() {
            shared.resetForTesting()
        }

        private fun createRawBuilder(context: Context): CronetEngine.Builder =
            CronetEngine.Builder(context)

        private fun configureDefaultBuilder(builder: CronetEngine.Builder): CronetEngine.Builder =
            builder
                .enableHttp2(true)
                .enableQuic(false)
    }
}
