package io.github.khirohis.flutter_turbo_fetch

import okhttp3.ConnectionPool
import okhttp3.Dispatcher
import okhttp3.OkHttpClient
import okhttp3.Protocol
import java.security.SecureRandom
import java.security.cert.X509Certificate
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.TimeUnit
import javax.net.ssl.HostnameVerifier
import javax.net.ssl.SSLContext
import javax.net.ssl.SSLSocketFactory
import javax.net.ssl.TrustManager
import javax.net.ssl.X509TrustManager

/**
 * Lazily initialized, process-lifetime OkHttp client manager responsible for maintaining
 * fixed HTTP/2 defaults, optional host-provided client factory customization, and bounded caching
 * of per-request derived clients (timeouts, redirects, and deprecated insecure TLS).
 */
internal class OkHttpClientManager(
    private val defaultFactory: OkHttpClientFactory = defaultClientFactory
) {
    constructor(baseClient: OkHttpClient) : this(OkHttpClientFactory { baseClient })

    private data class DerivedClientKey(
        val connectTimeoutMs: Long?,
        val receiveTimeoutMs: Long?,
        val sendTimeoutMs: Long?,
        val followRedirects: Boolean,
        val allowBadCertificates: Boolean
    )

    private class DerivedClientCache(
        private val maxEntries: Int
    ) {
        private val entries = ConcurrentHashMap<DerivedClientKey, OkHttpClient>()
        private val insertionOrder = ArrayDeque<DerivedClientKey>()

        val size: Int
            get() = entries.size

        inline fun getOrPut(
            key: DerivedClientKey,
            create: () -> OkHttpClient
        ): OkHttpClient {
            entries[key]?.let { return it }
            val created = create()
            synchronized(entries) {
                entries[key]?.let { return it }
                if (entries.size >= maxEntries) {
                    insertionOrder.removeFirstOrNull()?.let { entries.remove(it) }
                }
                entries[key] = created
                insertionOrder.addLast(key)
                return created
            }
        }
    }

    private class ClientState(
        val baseClient: OkHttpClient,
        val derivedClients: DerivedClientCache = DerivedClientCache(MAX_DERIVED_CLIENTS)
    )

    @Volatile
    private var state: ClientState? = null

    private var customFactory: OkHttpClientFactory? = null

    internal val isInitialized: Boolean
        get() = state != null

    internal val derivedClientCacheSize: Int
        get() = state?.derivedClients?.size ?: 0

    @Synchronized
    fun setClientFactory(factory: OkHttpClientFactory?) {
        if (state != null) {
            throw IllegalStateException(
                "OkHttpClient has already been initialized. " +
                    "Call FlutterTurboFetchOkHttp.setClientFactory() in Application.onCreate() before the first request."
            )
        }
        customFactory = factory
    }

    private fun ensureState(): ClientState {
        state?.let { return it }
        synchronized(this) {
            state?.let { return it }
            val activeFactory = customFactory ?: defaultFactory
            val createdClient = activeFactory.create(createDefaultBaseClientBuilder())
            val createdState = ClientState(baseClient = createdClient)
            state = createdState
            return createdState
        }
    }

    fun ensureReady() {
        // Intentionally no-op: client creation is deferred until the first request.
    }

    internal fun ensureClient(): OkHttpClient = ensureState().baseClient

    fun acquireClient(request: TurboHttpRequest): OkHttpClient {
        val currentState = ensureState()
        val connectTimeoutMs = normalizeTimeoutMs(request.connectTimeoutMs)
        val receiveTimeoutMs = normalizeTimeoutMs(request.receiveTimeoutMs)
        val sendTimeoutMs = normalizeTimeoutMs(request.sendTimeoutMs)
        val key = DerivedClientKey(
            connectTimeoutMs = connectTimeoutMs,
            receiveTimeoutMs = receiveTimeoutMs,
            sendTimeoutMs = sendTimeoutMs,
            followRedirects = request.followRedirects,
            allowBadCertificates = request.allowBadCertificates
        )
        return currentState.derivedClients.getOrPut(key) {
            buildDerivedClient(
                sharedClient = currentState.baseClient,
                connectTimeoutMs = connectTimeoutMs,
                receiveTimeoutMs = receiveTimeoutMs,
                sendTimeoutMs = sendTimeoutMs,
                followRedirects = request.followRedirects,
                allowBadCertificates = request.allowBadCertificates
            )
        }
    }

    @Synchronized
    internal fun resetForTesting() {
        state = null
        customFactory = null
    }

    private fun buildDerivedClient(
        sharedClient: OkHttpClient,
        connectTimeoutMs: Long?,
        receiveTimeoutMs: Long?,
        sendTimeoutMs: Long?,
        followRedirects: Boolean,
        allowBadCertificates: Boolean
    ): OkHttpClient {
        val clientBuilder = sharedClient.newBuilder()
            .followRedirects(followRedirects)
            .followSslRedirects(followRedirects)

        connectTimeoutMs?.let {
            clientBuilder.connectTimeout(it, TimeUnit.MILLISECONDS)
        }
        receiveTimeoutMs?.let {
            clientBuilder.readTimeout(it, TimeUnit.MILLISECONDS)
        }
        sendTimeoutMs?.let {
            clientBuilder.writeTimeout(it, TimeUnit.MILLISECONDS)
        }

        if (allowBadCertificates) {
            configureInsecureTls(clientBuilder)
        }

        return clientBuilder.build()
    }

    private fun configureInsecureTls(builder: OkHttpClient.Builder) {
        builder.sslSocketFactory(insecureSslSocketFactory, insecureTrustManager)
        builder.hostnameVerifier(insecureHostnameVerifier)
    }

    companion object {
        private const val DEFAULT_MAX_REQUESTS = 64
        private const val DEFAULT_MAX_REQUESTS_PER_HOST = 32
        private const val DEFAULT_MAX_IDLE_CONNECTIONS = 16
        private const val MAX_DERIVED_CLIENTS = 16

        private val defaultClientFactory = OkHttpClientFactory { defaultBuilder ->
            defaultBuilder.build()
        }

        internal val shared: OkHttpClientManager = OkHttpClientManager()

        internal fun resetSharedForTesting() {
            shared.resetForTesting()
        }

        private val insecureTrustManager: X509TrustManager by lazy {
            object : X509TrustManager {
                override fun checkClientTrusted(chain: Array<X509Certificate>, authType: String) {}
                override fun checkServerTrusted(chain: Array<X509Certificate>, authType: String) {}
                override fun getAcceptedIssuers(): Array<X509Certificate> = arrayOf()
            }
        }

        private val insecureSslSocketFactory: SSLSocketFactory by lazy {
            val sslContext = SSLContext.getInstance("TLS")
            sslContext.init(null, arrayOf<TrustManager>(insecureTrustManager), SecureRandom())
            sslContext.socketFactory
        }

        private val insecureHostnameVerifier: HostnameVerifier by lazy {
            HostnameVerifier { _, _ -> true }
        }

        private fun normalizeTimeoutMs(timeoutMs: Long?): Long? =
            timeoutMs?.coerceIn(0L, Int.MAX_VALUE.toLong())

        private fun createDispatcher(): Dispatcher = Dispatcher().apply {
            maxRequests = DEFAULT_MAX_REQUESTS
            maxRequestsPerHost = DEFAULT_MAX_REQUESTS_PER_HOST
        }

        private fun createDefaultBaseClientBuilder(): OkHttpClient.Builder =
            OkHttpClient.Builder()
                .dispatcher(createDispatcher())
                .connectionPool(ConnectionPool(DEFAULT_MAX_IDLE_CONNECTIONS, 5, TimeUnit.MINUTES))
                .protocols(listOf(Protocol.HTTP_2, Protocol.HTTP_1_1))
    }
}
