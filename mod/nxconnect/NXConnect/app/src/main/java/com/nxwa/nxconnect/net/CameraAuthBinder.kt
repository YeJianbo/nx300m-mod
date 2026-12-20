// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import java.net.HttpURLConnection
import java.net.Socket
import java.net.URL

/** Credentials stay on the two explicitly selected MOD endpoints. */
class CameraAuthBinder(
    private val delegate: HttpBinder,
    private val host: String,
    private val ports: Set<Int>,
    key: String,
) : HttpBinder {
    private val authorization: String

    init {
        require(key.matches(Regex("[0-9a-f]{16}"))) { "连接密钥格式无效" }
        // java.util.Base64 starts at Android 26; keep the HTTP-only binder
        // usable in JVM checks and on the app's Android 24 minimum.
        val bytes = "nxmod:$key".toByteArray(Charsets.US_ASCII)
        val alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
        authorization = "Basic " + buildString {
            for (i in bytes.indices step 3) {
                val a = bytes[i].toInt() and 255
                val b = if (i + 1 < bytes.size) bytes[i + 1].toInt() and 255 else 0
                val c = if (i + 2 < bytes.size) bytes[i + 2].toInt() and 255 else 0
                append(alphabet[a shr 2]); append(alphabet[((a and 3) shl 4) or (b shr 4)])
                append(if (i + 1 < bytes.size) alphabet[((b and 15) shl 2) or (c shr 6)] else '=')
                append(if (i + 2 < bytes.size) alphabet[c and 63] else '=')
            }
        }
    }

    override fun bind(conn: HttpURLConnection) {
        delegate.bind(conn)
        val url = conn.url
        val port = if (url.port < 0) url.defaultPort else url.port
        if (url.protocol == "http" && url.host.equals(host, ignoreCase = true) && port in ports) {
            conn.setRequestProperty("Authorization", authorization)
            // Never forward camera credentials along a redirect.
            conn.instanceFollowRedirects = false
        }
    }

    override fun openConnection(url: URL): HttpURLConnection = delegate.openConnection(url).also(::bind)

    override fun bindSocket(socket: Socket) = delegate.bindSocket(socket)
}
