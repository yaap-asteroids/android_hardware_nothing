import co.aospa.glyph.data.model.NotificationFilter

fun main() {
    val base =
        NotificationFilter.Candidate(
            packageName = "com.whatsapp",
            channelId = "messages",
            isOngoing = false,
            isGroupSummary = false,
            isCallNotification = false,
            isCallAudioActive = false,
            isSilent = false,
            importance = NotificationFilter.IMPORTANCE_DEFAULT,
            canBypassDnd = false,
            interruptionFilter = NotificationFilter.INTERRUPTION_FILTER_ALL,
        )

    check(NotificationFilter.isWanted(base))
    check(!NotificationFilter.isWanted(base.copy(isSilent = true)))
    check(!NotificationFilter.isWanted(base.copy(importance = NotificationFilter.IMPORTANCE_DEFAULT - 1)))
    check(!NotificationFilter.isWanted(base.copy(isGroupSummary = true)))
    check(!NotificationFilter.isWanted(base.copy(isOngoing = true)))
    check(!NotificationFilter.isWanted(base.copy(isCallNotification = true)))
    check(!NotificationFilter.isWanted(base.copy(isCallAudioActive = true)))
    check(!NotificationFilter.isWanted(base.copy(interruptionFilter = 2, canBypassDnd = false)))
    check(NotificationFilter.isWanted(base.copy(interruptionFilter = 2, canBypassDnd = true)))
    println("PASS: notification filter suppresses silent notifs and active/VoIP calls")
}
