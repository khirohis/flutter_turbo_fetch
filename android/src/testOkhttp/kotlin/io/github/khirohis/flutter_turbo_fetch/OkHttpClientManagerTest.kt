package io.github.khirohis.flutter_turbo_fetch

import okhttp3.OkHttpClient
import okhttp3.Protocol
import java.util.Collections
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertIs
import kotlin.test.assertNotNull
import kotlin.test.assertNotSame
import kotlin.test.assertSame
import kotlin.test.assertTrue

internal class OkHttpClientManagerTest {
    private fun createRequest(
        connectTimeoutMs: Long? = 3000L,
        receiveTimeoutMs: Long? = 4000L,
        sendTimeoutMs: Long? = 5000L,
        followRedirects: Boolean = false,
        allowBadCertificates: Boolean = false
    ): TurboHttpRequest {
        return TurboHttpRequest(
            requestId = "client-test-req",
            url = "https://example.com/api",
            method = "GET",
            headers = emptyMap(),
            body = null,
            connectTimeoutMs = connectTimeoutMs,
            receiveTimeoutMs = receiveTimeoutMs,
            sendTimeoutMs = sendTimeoutMs,
            followRedirects = followRedirects,
            allowBadCertificates = allowBadCertificates,
            maxResponseBytes = null
        )
    }

    @Test
    fun constructor_andEnsureReady_doNotInstantiateClientEagerly() {
        val factoryCalls = AtomicInteger(0)
        val manager = OkHttpClientManager(OkHttpClientFactory { defaultBuilder ->
            factoryCalls.incrementAndGet()
            defaultBuilder.build()
        })

        assertFalse(manager.isInitialized)
        assertEquals(0, factoryCalls.get())
        assertEquals(0, manager.derivedClientCacheSize)

        manager.ensureReady()
        assertFalse(manager.isInitialized)
        assertEquals(0, factoryCalls.get())
    }

    @Test
    fun ensureClient_lazilyCreatesAndReusesSharedClientWithFixedDispatcherLimits() {
        val manager = OkHttpClientManager()
        assertFalse(manager.isInitialized)

        val firstClient = manager.ensureClient()
        assertTrue(manager.isInitialized)
        assertEquals(64, firstClient.dispatcher.maxRequests)
        assertEquals(32, firstClient.dispatcher.maxRequestsPerHost)
        assertEquals(listOf(Protocol.HTTP_2, Protocol.HTTP_1_1), firstClient.protocols)

        val secondClient = manager.ensureClient()
        assertSame(firstClient, secondClient)
    }

    @Test
    fun ensureClient_concurrentFirstAccess_invokesFactoryExactlyOnceAndRejectsConcurrentSetFactory() {
        val factoryCalls = AtomicInteger(0)
        val factoryEntered = CountDownLatch(1)
        val releaseFactory = CountDownLatch(1)
        val manager = OkHttpClientManager(OkHttpClientFactory { defaultBuilder ->
            factoryCalls.incrementAndGet()
            factoryEntered.countDown()
            assertTrue(releaseFactory.await(5, TimeUnit.SECONDS))
            defaultBuilder.build()
        })

        val readerThreads = 6
        val concurrentReady = CountDownLatch(readerThreads + 1)
        val allDone = CountDownLatch(readerThreads + 2)
        val clients = Collections.synchronizedList(mutableListOf<OkHttpClient>())
        val setFactoryError = AtomicReference<Throwable?>()
        val pool = Executors.newFixedThreadPool(readerThreads + 2)

        try {
            // Thread 1 enters the synchronized factory block and pauses deterministically.
            pool.execute {
                try {
                    clients.add(manager.ensureClient())
                } finally {
                    allDone.countDown()
                }
            }
            assertTrue(factoryEntered.await(5, TimeUnit.SECONDS))

            // While thread 1 holds the initialization lock, launch concurrent readers and a setter.
            repeat(readerThreads) {
                pool.execute {
                    try {
                        concurrentReady.countDown()
                        clients.add(manager.ensureClient())
                    } finally {
                        allDone.countDown()
                    }
                }
            }
            pool.execute {
                try {
                    concurrentReady.countDown()
                    manager.setClientFactory { builder -> builder.build() }
                } catch (t: Throwable) {
                    setFactoryError.set(t)
                } finally {
                    allDone.countDown()
                }
            }

            assertTrue(concurrentReady.await(5, TimeUnit.SECONDS))
            releaseFactory.countDown()
            assertTrue(allDone.await(5, TimeUnit.SECONDS))
        } finally {
            pool.shutdownNow()
        }

        assertEquals(1, factoryCalls.get(), "Factory must be called exactly once under concurrent initialization")
        assertEquals(readerThreads + 1, clients.size)
        val expected = clients.first()
        for (client in clients) {
            assertSame(expected, client)
        }
        assertIs<IllegalStateException>(
            setFactoryError.get(),
            "setClientFactory() racing with first initialization must fail with IllegalStateException"
        )
    }

    @Test
    fun secondaryConstructor_withBaseClient_reusesProvidedClientLazily() {
        val customBaseClient = OkHttpClient.Builder().build()
        val manager = OkHttpClientManager(customBaseClient)
        assertFalse(manager.isInitialized)

        val client = manager.ensureClient()
        assertSame(customBaseClient, client)
        assertFalse(client.dispatcher.executorService.isShutdown)
    }

    @Test
    fun acquireClient_appliesPerRequestTimeoutsRedirectsAndInsecureTls() {
        val manager = OkHttpClientManager()
        val request = createRequest(
            connectTimeoutMs = 1500L,
            receiveTimeoutMs = 2500L,
            sendTimeoutMs = 3500L,
            followRedirects = false,
            allowBadCertificates = true
        )

        val derivedClient = manager.acquireClient(request)
        assertEquals(1500, derivedClient.connectTimeoutMillis)
        assertEquals(2500, derivedClient.readTimeoutMillis)
        assertEquals(3500, derivedClient.writeTimeoutMillis)
        assertFalse(derivedClient.followRedirects)
        assertFalse(derivedClient.followSslRedirects)
        assertNotNull(derivedClient.x509TrustManager)

        // Verify insecure TLS instances are shared across requests to preserve ConnectionPool reuse
        val secondDerivedClient = manager.acquireClient(request)
        assertSame(derivedClient.sslSocketFactory, secondDerivedClient.sslSocketFactory)
        assertSame(derivedClient.x509TrustManager, secondDerivedClient.x509TrustManager)
        assertSame(derivedClient.hostnameVerifier, secondDerivedClient.hostnameVerifier)
    }

    @Test
    fun acquireClient_withNullTimeouts_preservesOkHttpDefaults() {
        val manager = OkHttpClientManager()
        val request = createRequest(
            connectTimeoutMs = null,
            receiveTimeoutMs = null,
            sendTimeoutMs = null
        )

        val client = manager.acquireClient(request)
        // OkHttp default timeouts are 10,000 ms (10 seconds)
        assertEquals(10_000, client.connectTimeoutMillis)
        assertEquals(10_000, client.readTimeoutMillis)
        assertEquals(10_000, client.writeTimeoutMillis)
    }

    @Test
    fun acquireClient_clampsOutOfRangeTimeoutsAndSharesNormalizedCacheEntry() {
        val manager = OkHttpClientManager()
        val outOfRange = createRequest(
            connectTimeoutMs = -500L,
            receiveTimeoutMs = Int.MAX_VALUE.toLong() + 10_000L,
            sendTimeoutMs = -1L
        )
        val normalized = createRequest(
            connectTimeoutMs = 0L,
            receiveTimeoutMs = Int.MAX_VALUE.toLong(),
            sendTimeoutMs = 0L
        )

        val clampedClient = manager.acquireClient(outOfRange)
        assertEquals(0, clampedClient.connectTimeoutMillis)
        assertEquals(Int.MAX_VALUE, clampedClient.readTimeoutMillis)
        assertEquals(0, clampedClient.writeTimeoutMillis)

        // Clamped keys share the same derived client cache entry to avoid wasting cache capacity.
        assertSame(clampedClient, manager.acquireClient(normalized))
    }

    @Test
    fun acquireClient_reusesCachedDerivedClientForIdenticalConfig() {
        val manager = OkHttpClientManager()
        val requestA = createRequest(
            connectTimeoutMs = 2000L,
            receiveTimeoutMs = 3000L,
            sendTimeoutMs = 4000L,
            followRedirects = true,
            allowBadCertificates = false
        )
        val requestB = createRequest(
            connectTimeoutMs = 2000L,
            receiveTimeoutMs = 3000L,
            sendTimeoutMs = 4000L,
            followRedirects = true,
            allowBadCertificates = false
        )

        val first = manager.acquireClient(requestA)
        val second = manager.acquireClient(requestB)

        assertSame(first, second)
    }

    @Test
    fun acquireClient_distinguishesDerivedClientsByConfig() {
        val manager = OkHttpClientManager()
        val baseReq = createRequest(
            connectTimeoutMs = 2000L,
            receiveTimeoutMs = 3000L,
            sendTimeoutMs = 4000L,
            followRedirects = true,
            allowBadCertificates = false
        )
        val diffTimeoutReq = createRequest(
            connectTimeoutMs = 2500L,
            receiveTimeoutMs = 3000L,
            sendTimeoutMs = 4000L,
            followRedirects = true,
            allowBadCertificates = false
        )
        val diffRedirectReq = createRequest(
            connectTimeoutMs = 2000L,
            receiveTimeoutMs = 3000L,
            sendTimeoutMs = 4000L,
            followRedirects = false,
            allowBadCertificates = false
        )
        val diffTlsReq = createRequest(
            connectTimeoutMs = 2000L,
            receiveTimeoutMs = 3000L,
            sendTimeoutMs = 4000L,
            followRedirects = true,
            allowBadCertificates = true
        )

        val baseClient = manager.acquireClient(baseReq)
        val diffTimeoutClient = manager.acquireClient(diffTimeoutReq)
        val diffRedirectClient = manager.acquireClient(diffRedirectReq)
        val diffTlsClient = manager.acquireClient(diffTlsReq)

        assertNotSame(baseClient, diffTimeoutClient)
        assertNotSame(baseClient, diffRedirectClient)
        assertNotSame(baseClient, diffTlsClient)
        assertEquals(2500, diffTimeoutClient.connectTimeoutMillis)
        assertFalse(diffRedirectClient.followRedirects)
        assertFalse(diffRedirectClient.followSslRedirects)
    }

    @Test
    fun acquireClient_boundsDerivedClientCacheSize() {
        val manager = OkHttpClientManager()

        val firstClient = manager.acquireClient(createRequest(connectTimeoutMs = 100L))
        val secondClient = manager.acquireClient(createRequest(connectTimeoutMs = 200L))
        for (i in 3L..16L) {
            val client = manager.acquireClient(createRequest(connectTimeoutMs = i * 100L))
            assertEquals((i * 100L).toInt(), client.connectTimeoutMillis)
        }
        assertEquals(16, manager.derivedClientCacheSize)

        // Inserting a 17th distinct config evicts the oldest (1st) entry in FIFO order.
        manager.acquireClient(createRequest(connectTimeoutMs = 1700L))
        assertEquals(16, manager.derivedClientCacheSize)
        assertSame(secondClient, manager.acquireClient(createRequest(connectTimeoutMs = 200L)))
        assertNotSame(firstClient, manager.acquireClient(createRequest(connectTimeoutMs = 100L)))
    }

    // -------------------------------------------------------------------------
    // Phase B (S5): Factory Reentrancy Safety & Lock-Free Hook Invocation
    // -------------------------------------------------------------------------

    @Test
    fun setClientFactory_reentrantFromInsideFactoryCreate_throwsIllegalStateExceptionWithoutOverwriting() {
        lateinit var manager: OkHttpClientManager
        val reentrantSetError = AtomicReference<Throwable?>()
        val createdClient = OkHttpClient.Builder().build()

        manager = OkHttpClientManager()
        manager.setClientFactory { _ ->
            try {
                manager.setClientFactory { builder -> builder.build() }
            } catch (t: Throwable) {
                reentrantSetError.set(t)
            }
            createdClient
        }

        val acquired = manager.ensureClient()
        assertSame(createdClient, acquired)
        assertIs<IllegalStateException>(
            reentrantSetError.get(),
            "Reentrant setClientFactory() inside create() must fail with IllegalStateException"
        )
    }

    @Test
    fun ensureClient_reentrantFromInsideFactoryCreate_throwsIllegalStateExceptionWithoutStackOverflow() {
        lateinit var manager: OkHttpClientManager
        val reentrantAcquireError = AtomicReference<Throwable?>()
        val createdClient = OkHttpClient.Builder().build()

        manager = OkHttpClientManager()
        manager.setClientFactory { _ ->
            try {
                manager.ensureClient()
            } catch (t: Throwable) {
                reentrantAcquireError.set(t)
            }
            createdClient
        }

        val acquired = manager.ensureClient()
        assertSame(createdClient, acquired)
        assertIs<IllegalStateException>(
            reentrantAcquireError.get(),
            "Reentrant ensureClient() inside create() must fail with IllegalStateException instead of StackOverflowError"
        )
    }

    @Test
    fun setClientFactory_concurrentWhileFactoryIsRunning_failsImmediatelyWithoutBlockingOnFactoryLock() {
        val factoryEntered = CountDownLatch(1)
        val releaseFactory = CountDownLatch(1)
        val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
            factoryEntered.countDown()
            assertTrue(releaseFactory.await(5, TimeUnit.SECONDS))
            builder.build()
        })

        val pool = Executors.newSingleThreadExecutor()
        val initDone = CountDownLatch(1)
        try {
            pool.execute {
                try {
                    manager.ensureClient()
                } finally {
                    initDone.countDown()
                }
            }
            assertTrue(factoryEntered.await(5, TimeUnit.SECONDS))

            // While factory is blocked, setClientFactory() on another thread must fail immediately
            // (proving factory executes outside the registration lock without deadlock).
            assertFailsWith<IllegalStateException> {
                manager.setClientFactory { builder -> builder.build() }
            }

            releaseFactory.countDown()
            assertTrue(initDone.await(5, TimeUnit.SECONDS))
        } finally {
            releaseFactory.countDown()
            pool.shutdownNow()
        }
    }

    // -------------------------------------------------------------------------
    // Should Fix (S-8): Single-Flight Failure Sharing on Concurrent Initialization
    // -------------------------------------------------------------------------

    @Test
    fun ensureClient_concurrentRequestsDuringFailingFactory_shareSingleFailureAndSubsequentRequestRetries() {
        val factoryCalls = AtomicInteger(0)
        val factoryEntered = CountDownLatch(1)
        val releaseFactory = CountDownLatch(1)
        val shouldFail = java.util.concurrent.atomic.AtomicBoolean(true)
        val manager = OkHttpClientManager(OkHttpClientFactory { builder ->
            factoryCalls.incrementAndGet()
            factoryEntered.countDown()
            assertTrue(releaseFactory.await(5, TimeUnit.SECONDS))
            if (shouldFail.get()) {
                throw IllegalStateException("Transient factory failure")
            }
            builder.build()
        })

        val errors = Collections.synchronizedList(mutableListOf<Throwable>())
        val allDone = CountDownLatch(3)

        val leader = Thread {
            try {
                manager.ensureClient()
            } catch (t: Throwable) {
                errors.add(t)
            } finally {
                allDone.countDown()
            }
        }
        val waiter1 = Thread {
            try {
                manager.ensureClient()
            } catch (t: Throwable) {
                errors.add(t)
            } finally {
                allDone.countDown()
            }
        }
        val waiter2 = Thread {
            try {
                manager.ensureClient()
            } catch (t: Throwable) {
                errors.add(t)
            } finally {
                allDone.countDown()
            }
        }

        leader.start()
        assertTrue(factoryEntered.await(5, TimeUnit.SECONDS))

        waiter1.start()
        waiter2.start()

        // Deterministically wait until both waiters are blocked on initCondition.await().
        val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
        while ((waiter1.state != Thread.State.WAITING || waiter2.state != Thread.State.WAITING) &&
            System.nanoTime() < deadline
        ) {
            Thread.sleep(5)
        }
        assertEquals(Thread.State.WAITING, waiter1.state)
        assertEquals(Thread.State.WAITING, waiter2.state)

        releaseFactory.countDown()
        assertTrue(allDone.await(5, TimeUnit.SECONDS))

        assertEquals(1, factoryCalls.get(), "Concurrent waiters must share the single failed attempt without re-running factory")
        assertEquals(3, errors.size, "All 3 concurrent callers must receive the failure")
        assertTrue(errors.all { it is IllegalStateException && it.message == "Transient factory failure" })
        assertFalse(manager.isInitialized, "Manager must remain uninitialized after failed attempt")

        // Subsequent new request must be able to retry cleanly and succeed.
        shouldFail.set(false)
        val client = manager.ensureClient()
        assertTrue(manager.isInitialized)
        assertNotNull(client)
        assertEquals(2, factoryCalls.get(), "Subsequent retry must invoke factory once more")
    }
}
