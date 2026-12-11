package io.github.khirohis.flutter_turbo_fetch

import org.chromium.net.CronetEngine

/**
 * Factory interface for customizing or supplying the process-wide [CronetEngine] used by
 * `flutter_turbo_fetch` on Android when built with `flutter_turbo_fetch.androidEngine=cronet`.
 *
 * Implementations may customize [defaultBuilder] (pre-configured with HTTP/2 enabled and QUIC
 * disabled) and return `defaultBuilder.build()`, or return an existing host-managed
 * [CronetEngine] instance.
 *
 * Note: [create] is invoked on a background worker thread during the first HTTP request and
 * must not depend on the Android main/UI thread.
 */
fun interface CronetEngineFactory {
    fun create(defaultBuilder: CronetEngine.Builder): CronetEngine
}

/**
 * Public Android Cronet configuration entry point for `flutter_turbo_fetch`.
 *
 * Register a custom [CronetEngineFactory] in `Application.onCreate()` before the first HTTP
 * request is issued. The created engine is lazily initialized on a background thread on the first
 * request and retained as a process-lifetime singleton (never shut down by the plugin on Flutter
 * engine detach).
 */
object FlutterTurboFetchCronet {
    /**
     * Registers (or clears with `null`) the factory used to create the shared [CronetEngine].
     *
     * Must be called before the engine is lazily initialized on the first request.
     *
     * @throws IllegalStateException if the shared [CronetEngine] has already been initialized.
     */
    @JvmStatic
    fun setEngineFactory(factory: CronetEngineFactory?) {
        CronetClientManager.shared.setEngineFactory(factory)
    }
}
