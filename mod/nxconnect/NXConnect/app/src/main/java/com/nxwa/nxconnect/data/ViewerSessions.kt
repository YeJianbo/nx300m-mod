// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.transfer.CardOrigin

/** Lists stay in the camera session instead of crossing Android's Binder size limit. */
object ViewerSessions {
    /**
     * Source connection a selection was made on: the exact instance, its stable
     * identity and the card token available at selection time. Clearing the
     * sessions (on connect) drops the binding with the list, so an old
     * selection can never be rebound to a newer connection.
     */
    data class Binding(
        val camera: NxCamera,
        val cameraIdentity: String,
        val cardIdentity: String?,
        /** Card basis of the displayed listing this selection came from. */
        val cardOrigin: CardOrigin = CardOrigin.UNKNOWN,
        /** False when the frozen listing source was invalid (probe disagreement/failure). */
        val sourceValid: Boolean = true,
    )

    private data class Entry(val images: List<MediaGroup>, val binding: Binding?)

    private val lists = mutableMapOf<String, Entry>()

    @Synchronized fun create(images: List<MediaGroup>): String {
        val id = java.util.UUID.randomUUID().toString()
        lists[id] = Entry(images.toList(), null)
        return id
    }

    @Synchronized fun createBound(images: List<MediaGroup>, camera: NxCamera, cardIdentity: String?): String =
        createBound(images, camera, cardIdentity, CardOrigin.UNKNOWN, true)

    @Synchronized fun createBound(
        images: List<MediaGroup>,
        camera: NxCamera,
        cardIdentity: String?,
        cardOrigin: CardOrigin,
        sourceValid: Boolean,
    ): String {
        val id = java.util.UUID.randomUUID().toString()
        lists[id] = Entry(images.toList(), Binding(camera, camera.downloadIdentity, cardIdentity, cardOrigin, sourceValid))
        return id
    }

    @Synchronized fun get(id: String): List<MediaGroup>? = lists[id]?.images
    @Synchronized fun binding(id: String): Binding? = lists[id]?.binding
    @Synchronized fun update(id: String, images: List<MediaGroup>) {
        lists[id]?.let { lists[id] = it.copy(images = images.toList()) }
    }
    @Synchronized fun release(id: String) { lists.remove(id) }
    @Synchronized fun clear() { lists.clear() }
}
