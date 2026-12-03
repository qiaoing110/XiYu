package com.keyscafe.unlock

import io.github.libxposed.api.XposedModule
import java.util.Collections
import java.util.concurrent.ConcurrentHashMap

internal fun cnWalletSpoof(key: String?): String? = when (key) {
    "ro.csc.sales_code",
    "persist.omc.sales_code",
    "ril.sales_code",
    "ro.boot.sales_code",
    "ro.omc.sales_code",
    "persist.sys.omc_sales_code",
    "ro.csc.omc_sales_code" -> "CHC"

    "ro.csc.countryiso_code",
    "ro.boot.countryiso_code",
    "ro.csc.omc_countryiso_code" -> "CN"

    "ro.csc.country_code",
    "ro.boot.country_code",
    "ro.csc.omc_country_code" -> "China"

    else -> null
}

object WalletHooks {

    val TARGET_PACKAGES = setOf(
        "com.samsung.android.spay",
        "com.samsung.android.spayfw",
        "com.unionpay.tsmservice",
        "com.samsung.android.samsungpass",
        "com.samsung.android.mobileservice",
        "com.samsung.android.dkey"
    )

    private val CONST_SPOOF = mapOf(
        "getSalesCode" to "CHC",
        "getCountryIso" to "CN",
        "getCountryCode" to "China"
    )

    private val loggedKeys: MutableSet<String> = Collections.newSetFromMap(ConcurrentHashMap())

    @Volatile
    private var installed = false

    fun install(module: XposedModule, classLoader: ClassLoader) {
        if (installed) return
        val enabled = runCatching {
            module.getRemotePreferences(Prefs.GROUP).getBoolean(Prefs.CN_WALLET, false)
        }.getOrDefault(false)
        if (!enabled) return
        installed = true

        hookSemProperties(module, classLoader)
        hookSystemProperties(module, classLoader)
        XLog.i("WalletHooks: 就绪")
    }

    private fun resolveBootClass(name: String, classLoader: ClassLoader): Class<*>? =
        runCatching { Class.forName(name) }.getOrNull() ?: Reflect.findClassIfExists(name, classLoader)

    private fun hookSystemProperties(module: XposedModule, classLoader: ClassLoader) {
        val cls = resolveBootClass("android.os.SystemProperties", classLoader) ?: return
        cls.declaredMethods
            .filter {
                it.name in setOf("get", "native_get") &&
                    it.returnType == String::class.java &&
                    it.parameterTypes.firstOrNull() == String::class.java
            }
            .forEach { m ->
                XLog.safe("WalletHooks.SystemProperties.${m.name}") {
                    module.hook(m).intercept { chain ->
                        val key = chain.getArg(0) as? String
                        val fake = cnWalletSpoof(key)
                        if (fake != null) {
                            if (key != null && loggedKeys.add("sp:$key")) {
                                XLog.i("WalletHooks: SystemProperties.$key -> $fake")
                            }
                            fake
                        } else {
                            chain.proceed()
                        }
                    }
                }
            }
    }

    private fun hookSemProperties(module: XposedModule, classLoader: ClassLoader) {
        val cls = resolveBootClass("android.os.SemSystemProperties", classLoader) ?: return
        cls.declaredMethods.forEach { m ->
            when {
                m.name == "get" &&
                    m.returnType == String::class.java &&
                    m.parameterTypes.firstOrNull() == String::class.java -> {
                    XLog.safe("WalletHooks.SemSystemProperties.get") {
                        module.hook(m).intercept { chain ->
                            val key = chain.getArg(0) as? String
                            val fake = cnWalletSpoof(key)
                            if (fake != null) {
                                if (key != null && loggedKeys.add("sem:$key")) {
                                    XLog.i("WalletHooks: SemSystemProperties.$key -> $fake")
                                }
                                fake
                            } else {
                                chain.proceed()
                            }
                        }
                    }
                }
                m.name in CONST_SPOOF && m.parameterCount == 0 && m.returnType == String::class.java -> {
                    val value = CONST_SPOOF.getValue(m.name)
                    XLog.safe("WalletHooks.SemSystemProperties.${m.name}") {
                        module.hook(m).intercept {
                            if (loggedKeys.add("sem:${m.name}()")) {
                                XLog.i("WalletHooks: SemSystemProperties.${m.name}() -> $value")
                            }
                            value
                        }
                    }
                }
            }
        }
    }
}
