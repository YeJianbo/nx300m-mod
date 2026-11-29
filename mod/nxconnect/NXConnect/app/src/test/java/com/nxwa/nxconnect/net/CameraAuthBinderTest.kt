// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import java.net.HttpURLConnection
import java.net.URL
import java.util.Base64
import org.junit.Assert.*
import org.junit.Test

class CameraAuthBinderTest {
    private class Connection(url: URL) : HttpURLConnection(url) {
        override fun connect() = Unit
        override fun disconnect() = Unit
        override fun usingProxy() = false
    }

    private val key = "0123456789abcdef"
    private fun open(url: String): HttpURLConnection = CameraAuthBinder(object : HttpBinder {
        override fun bind(conn: HttpURLConnection) { conn.setRequestProperty("X-Route", "bound") }
        override fun openConnection(url: URL): HttpURLConnection = Connection(url).also(::bind)
    }, "camera", setOf(8781), key).openConnection(URL(url))

    @Test fun selectedEndpointReceivesValidBasicHeader() {
        val conn = open("http://camera:8781/api/v1/auth/status")
        assertEquals("Basic " + Base64.getEncoder().encodeToString("nxmod:$key".toByteArray()), conn.getRequestProperty("Authorization"))
        assertEquals("bound", conn.getRequestProperty("X-Route"))
        assertFalse(conn.instanceFollowRedirects)
    }

    @Test fun credentialsNeverReachOtherHostsPortsOrSchemes() {
        for (url in listOf("http://elsewhere:8781/", "http://camera:80/", "https://camera:8781/"))
            assertNull(open(url).getRequestProperty("Authorization"))
    }

    @Test fun legacyProfileDoesNotRequireAuthentication() {
        assertFalse(CameraProfile.fromInfo("{\"model\":\"NX300M\"}").httpAuth)
        assertTrue(CameraProfile.fromInfo("{\"model\":\"NX300M\",\"http_auth\":true}").httpAuth)
    }

    @Test(expected = IllegalArgumentException::class) fun malformedStoredKeyIsRejected() {
        CameraAuthBinder(HttpBinder.None, "camera", setOf(8781), "bad\r\nHeader: value")
    }
}
