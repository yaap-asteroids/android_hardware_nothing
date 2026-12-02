/*
 * SPDX-FileCopyrightText: Paranoid Android
 * SPDX-License-Identifier: Apache-2.0
 */

package co.aospa.glyph.data.model

/** Filtering policy that suppresses glyphs on silent notifications and during active or VoIP calls. */
object NotificationFilter {
    const val IMPORTANCE_DEFAULT = 3
    const val INTERRUPTION_FILTER_ALL = 1

    /** Snapshot of notification and call audio state needed to evaluate glyph eligibility. */
    data class Candidate(
        val packageName: String,
        val channelId: String?,
        val isOngoing: Boolean,
        val isGroupSummary: Boolean,
        val isCallNotification: Boolean,
        val isCallAudioActive: Boolean,
        val isSilent: Boolean,
        val importance: Int?,
        val canBypassDnd: Boolean,
        val interruptionFilter: Int,
    )

    fun isWanted(candidate: Candidate): Boolean {
        if (candidate.isCallAudioActive || candidate.isCallNotification) return false
        if (candidate.isOngoing || candidate.isGroupSummary || candidate.isSilent) return false
        if (candidate.packageName in APPS_TO_IGNORE) return false
        if ("${candidate.packageName}:${candidate.channelId}" in NOTIFICATIONS_TO_IGNORE) return false
        if (candidate.interruptionFilter > INTERRUPTION_FILTER_ALL && !candidate.canBypassDnd) {
            return false
        }
        val importance = candidate.importance
        return importance == null || importance >= IMPORTANCE_DEFAULT
    }
}
