#include "Limelight-internal.h"

#include <rs.h>

#if defined(LC_DEBUG) && !defined(LC_FUZZING)
// This enables FEC validation mode with a synthetic drop
// and recovered packet checks vs the original input. It
// is on by default for debug builds.
#define FEC_VALIDATION_MODE
#define FEC_VERBOSE
#endif

// Don't try speculative RFI for 5 minutes after seeing
// an out of order packet or incorrect prediction
#define SPECULATIVE_RFI_COOLDOWN_PERIOD_US 300000000

// RTP packets use a 90 KHz presentation timestamp clock
#define PTS_DIVISOR 90

// Frame indexes on an unencrypted stream are not authenticated. A packet may run ahead of
// the current frame by at most the frames the host could have produced since the bound's
// origin (twice the negotiated rate, so a host catching up after a stall is never refused)
// plus two seconds of slack for bursts and the host's bootstrap placeholders. A real stall
// advances the bound with the clock; one forged datagram cannot park currentFrameNumber
// tens of thousands of frames ahead and blank the stream until the host's counter catches
// up (C27-01). The origin is NOT the current block's receive stamp: a kernel backlog
// drained in milliseconds after a stall of this thread re-stamps that on every buffered
// block, which left the live frames behind the backlog rejected (C28-01); see
// updateFrameAdvanceOrigin().
#define FRAME_ADVANCE_SLACK_SECONDS 2
static uint64_t negotiatedFps(void) {
    return StreamConfig.fps > 0 ? (uint64_t)StreamConfig.fps : 60;
}
static bool isFrameAdvancePlausible(PRTP_VIDEO_QUEUE queue, uint32_t frameIndex) {
    uint64_t fps, elapsedUs, maxAhead;

    if (queue->advanceBaseTimeUs == 0) {
        // Nothing admitted yet: the host's first frame index is whatever it is
        return true;
    }
    fps = negotiatedFps();
    elapsedUs = PltGetMicroseconds() - queue->advanceBaseTimeUs;
    maxAhead = (elapsedUs * fps * 2) / 1000000 + fps * FRAME_ADVANCE_SLACK_SECONDS;
    // Frame indexes use the full 32-bit wire value, unlike RTP sequence numbers.
    return U32(frameIndex - queue->currentFrameNumber) <= maxAhead;
}

// Called when a block is (re)initialised for frameIndex, before currentFrameNumber moves.
// The origin moves to now on the first block, or when the admitted jump is larger than a
// second of frames (the stall credit is spent, so a forged packet admitted inside a
// legitimate window cannot reuse it); after a gap it stays at the block before the gap
// (the host may have produced frames we have not seen since then); on paced delivery it
// follows the clock; during a burst of contiguous blocks (a drained backlog) it stays put,
// so the live frames behind the backlog are admitted against the pre-stall origin.
static void updateFrameAdvanceOrigin(PRTP_VIDEO_QUEUE queue, uint32_t frameIndex, uint64_t nowUs) {
    uint64_t fps = negotiatedFps();
    uint64_t gapUs = nowUs - queue->lastBlockRecvTimeUs;
    uint32_t jump = U32(frameIndex - queue->currentFrameNumber);  // 0 = contiguous

    if (queue->lastBlockRecvTimeUs == 0 || jump > fps) {
        queue->advanceBaseTimeUs = nowUs;
    }
    else if (gapUs > 2000000 / fps) {
        queue->advanceBaseTimeUs = queue->lastBlockRecvTimeUs;
    }
    else if (gapUs >= 1000000 / (2 * fps)) {
        queue->advanceBaseTimeUs = nowUs;
    }
    queue->lastBlockRecvTimeUs = nowUs;
}

// After the final data packet of an unprotected PyroWave block arrives, give
// interior holes a short reorder interval before delivering the usable frame.
#define PYROWAVE_PACKET_SILENCE_US 1000

// Once the block's final data packet has arrived and the client's on-time
// deadline has passed, shorten the reorder allowance for interior holes.
#define PYROWAVE_LATE_PACKET_SILENCE_US 250

// PyroWave loss must cost detail, not timing. A receiver that drops whole USB
// transfers loses runs of 12-16 packets, often including the frame's final
// packets; waiting for the next frame then delivers this one 5+ ms late and
// stutters. Without the final packet, silence is the only evidence the host has
// finished, so the allowance must exceed a host pacing gap: Vibeshine sends 1 ms
// groups, with timer overshoot measured up to ~1.1 ms. Release after this much
// silence, or at the on-time deadline but never sooner than the late allowance.
#define PYROWAVE_TAIL_SILENCE_US 3000
#define PYROWAVE_LATE_TAIL_SILENCE_US 1200

static LiVideoReassemblyDeadlineCallback reassemblyDeadlineCallback;
static LiVideoFrameStartCallback frameStartCallback;

void LiSetVideoFrameStartCallback(LiVideoFrameStartCallback callback) {
    frameStartCallback = callback;
}

void LiSetVideoReassemblyDeadlineCallback(LiVideoReassemblyDeadlineCallback callback) {
    reassemblyDeadlineCallback = callback;
}

void RtpvInitializeQueue(PRTP_VIDEO_QUEUE queue) {
    reed_solomon_init();
    memset(queue, 0, sizeof(*queue));

    queue->currentFrameNumber = 1;
}

static void purgeListEntries(PRTPV_QUEUE_LIST list) {
    while (list->head != NULL) {
        PRTPV_QUEUE_ENTRY entry = list->head;
        list->head = entry->next;
        free(entry->packet);
    }

    list->tail = NULL;
    list->count = 0;
}

void RtpvCleanupQueue(PRTP_VIDEO_QUEUE queue) {
    purgeListEntries(&queue->pendingFecBlockList);
    purgeListEntries(&queue->completedFecBlockList);
    queue->pendingFrameDeadlineUs = 0;
    queue->pendingFrameDeadlinePrecise = false;
    queue->onTimeDeadlineQueried = false;
}

static void insertEntryIntoList(PRTPV_QUEUE_LIST list, PRTPV_QUEUE_ENTRY entry) {
    LC_ASSERT(entry->prev == NULL);
    LC_ASSERT(entry->next == NULL);

    if (list->head == NULL) {
        LC_ASSERT(list->count == 0);
        LC_ASSERT(list->tail == NULL);
        list->head = list->tail = entry;
    }
    else {
        LC_ASSERT(list->count != 0);
        PRTPV_QUEUE_ENTRY oldTail = list->tail;
        entry->prev = oldTail;
        LC_ASSERT(oldTail->next == NULL);
        oldTail->next = entry;
        list->tail = entry;
    }

    list->count++;
}

static void removeEntryFromList(PRTPV_QUEUE_LIST list, PRTPV_QUEUE_ENTRY entry) {
    LC_ASSERT(entry != NULL);
    LC_ASSERT(list->count != 0);
    LC_ASSERT(list->head != NULL);
    LC_ASSERT(list->tail != NULL);

    if (list->head == entry) {
        list->head = entry->next;
    }
    if (list->tail == entry) {
        list->tail = entry->prev;
    }

    if (entry->prev != NULL) {
        LC_ASSERT(entry->prev->next == entry);
        entry->prev->next = entry->next;
    }
    if (entry->next != NULL) {
        LC_ASSERT(entry->next->prev == entry);
        entry->next->prev = entry->prev;
    }

    entry->next = NULL;
    entry->prev = NULL;

    list->count--;
}

static void reportFinalFrameFecStatus(PRTP_VIDEO_QUEUE queue) {
    SS_FRAME_FEC_STATUS fecStatus;

    fecStatus.frameIndex = BE32(queue->currentFrameNumber);
    fecStatus.highestReceivedSequenceNumber = BE16(queue->receivedHighestSequenceNumber);
    fecStatus.nextContiguousSequenceNumber = BE16(queue->nextContiguousSequenceNumber);
    fecStatus.missingPacketsBeforeHighestReceived = BE16(queue->missingPackets);
    fecStatus.totalDataPackets = BE16(queue->bufferDataPackets);
    fecStatus.totalParityPackets = BE16(queue->bufferParityPackets);
    fecStatus.receivedDataPackets = BE16(queue->receivedDataPackets);
    fecStatus.receivedParityPackets = BE16(queue->receivedParityPackets);
    fecStatus.fecPercentage = (uint8_t)queue->fecPercentage;
    fecStatus.multiFecBlockIndex = (uint8_t)queue->multiFecCurrentBlockNumber;
    fecStatus.multiFecBlockCount = (uint8_t)(queue->multiFecLastBlockNumber + 1);

    connectionSendFrameFecStatus(&fecStatus);
}

// newEntry is contained within the packet buffer so we free the whole entry by freeing entry->packet
static bool queuePacket(PRTP_VIDEO_QUEUE queue, PRTPV_QUEUE_ENTRY newEntry, PRTP_PACKET packet, int length, bool isParity, bool isFecRecovery) {
    bool outOfSequence;

    LC_ASSERT(!(isFecRecovery && isParity));
    LC_ASSERT(!isBefore16(packet->sequenceNumber, queue->nextContiguousSequenceNumber));

    // Duplicate detection by bitmap, not by walking pendingFecBlockList: the caller
    // has already bounded the sequence number to [bufferLowest, bufferHighest], so
    // the offset indexes the block's bitmap directly. (The walk cost O(n) per packet
    // for the rest of a block once one packet was lost; with PyroWave's ~1000-shard
    // blocks that was ~500k node visits per lossy block on the receive thread.)
    {
        const uint32_t index = U16(packet->sequenceNumber - queue->bufferLowestSequenceNumber);
        LC_ASSERT(index < sizeof(queue->receivedBitmap) * 8);
        if (index >= sizeof(queue->receivedBitmap) * 8 ||
                (queue->receivedBitmap[index >> 3] & (uint8_t)(1u << (index & 7)))) {
            return false;
        }
        queue->receivedBitmap[index >> 3] |= (uint8_t)(1u << (index & 7));
    }

    // The contiguous prefix only grows when the next expected packet arrives; a
    // hole stops it, which is what the "behind our window" rejection relies on.
    if (packet->sequenceNumber == queue->nextContiguousSequenceNumber) {
        queue->nextContiguousSequenceNumber = U16(packet->sequenceNumber + 1);
    }

    // Out of sequence means behind a packet we already have. The highest received
    // sequence number is maintained by RtpvAddPacket after this returns, so on the
    // block's first packet it still holds the previous block's value: ignore it then.
    outOfSequence = queue->pendingFecBlockList.count != 0 &&
                    isBefore16(packet->sequenceNumber, queue->receivedHighestSequenceNumber);

    newEntry->packet = packet;
    newEntry->length = length;
    newEntry->isParity = isParity;
    newEntry->isLost = false;
    newEntry->prev = NULL;
    newEntry->next = NULL;
    newEntry->presentationTimeUs = ((uint64_t)packet->timestamp * 1000) / PTS_DIVISOR;
    newEntry->rtpTimestamp = packet->timestamp;

    // FEC recovery packets are synthesized by us, so don't use them to determine OOS data
    if (!isFecRecovery) {
        if (outOfSequence) {
            // This packet was received after a higher sequence number packet, so note that we
            // received an out of order packet to disable our speculative RFI recovery logic.
            queue->lastOosFramePresentationTimestamp = newEntry->presentationTimeUs;
            if (!queue->receivedOosData) {
                Limelog("Leaving speculative RFI mode after OOS video data at frame %u\n",
                        queue->currentFrameNumber);
                queue->receivedOosData = true;
            }
        }
        else if (queue->receivedOosData && newEntry->presentationTimeUs > queue->lastOosFramePresentationTimestamp + SPECULATIVE_RFI_COOLDOWN_PERIOD_US) {
            Limelog("Entering speculative RFI mode after sequenced video data at frame %u\n",
                    queue->currentFrameNumber);
            queue->receivedOosData = false;
        }
    }

    insertEntryIntoList(&queue->pendingFecBlockList, newEntry);

    return true;
}

#define PACKET_RECOVERY_FAILURE()                     \
    ret = -1;                                         \
    Limelog("FEC recovery returned corrupt packet %d" \
            " (frame %d)", rtpPacket->sequenceNumber, \
            queue->currentFrameNumber);               \
    free(packets[i]);                                 \
    continue

// Returns 0 if the frame is completely constructed
static int reconstructFrame(PRTP_VIDEO_QUEUE queue) {
    unsigned int totalPackets = queue->bufferDataPackets + queue->bufferParityPackets;
    unsigned int neededPackets = queue->bufferDataPackets;
    int ret;

    LC_ASSERT(totalPackets == U16(queue->bufferHighestSequenceNumber - queue->bufferLowestSequenceNumber) + 1U);

#ifdef FEC_VALIDATION_MODE
    // We'll need an extra packet to run in FEC validation mode, because we will
    // be "dropping" one below and recovering it using parity. However, some frames
    // are so large that FEC is disabled entirely, so don't wait for parity on those.
    neededPackets += queue->bufferParityPackets != 0 ? 1 : 0;
#endif

    LC_ASSERT(totalPackets - neededPackets <= queue->bufferParityPackets);

    if (queue->pendingFecBlockList.count < neededPackets) {
        // If we've never received OOS data from this host, we can predict whether this frame will be recoverable
        // based on the packets we've received (or not) so far. If the number of missing shards exceeds the total
        // needed shards, there is no hope of recovering the data. The only way we could recover this frame is by
        // receiving OOS data, which is unlikely because we've not seen any recently from this host.
        // PyroWave frames are delivered with holes (see completeBlockWithLostPackets()), so an
        // unrecoverable block is not a lost frame there.
        if (isReferenceFrameInvalidationEnabled() && !queue->reportedLostFrame && !queue->receivedOosData &&
                !(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE)) {
            // NB: We use totalPackets - neededPackets instead of just bufferParityPackets here because we require
            // one extra parity shard for recovery if we're in FEC validation mode.
            if (queue->missingPackets > totalPackets - neededPackets) {
                notifyFrameLost(queue->currentFrameNumber, true);
                queue->reportedLostFrame = true;
            }
            else {
                // Assert that there are enough remaining packets to possibly recover this frame.
                LC_ASSERT(neededPackets - queue->pendingFecBlockList.count <= U16(queue->bufferHighestSequenceNumber - queue->receivedHighestSequenceNumber));
            }
        }

        // Not enough data to recover yet
        return -1;
    }

    // If we make it here and reported a lost frame, we lied to the host. This can happen if we happen to get
    // unlucky and this particular frame happens to be the one with OOS data, but it should almost never happen.
    LC_ASSERT(queue->missingPackets <= queue->bufferParityPackets);
    LC_ASSERT(!queue->reportedLostFrame || queue->receivedOosData);
    if (queue->reportedLostFrame && !queue->receivedOosData) {
        // If it turns out that we lied to the host, stop further speculative RFI requests for a while.
        queue->receivedOosData = true;
        queue->lastOosFramePresentationTimestamp = queue->pendingFecBlockList.head->presentationTimeUs;
        Limelog("Leaving speculative RFI mode due to incorrect loss prediction of frame %u\n", queue->currentFrameNumber);
    }

#ifdef FEC_VALIDATION_MODE
    // If FEC is disabled or unsupported for this frame, we must bail early here.
    if (queue->bufferParityPackets == 0 &&
            queue->receivedDataPackets == queue->bufferDataPackets) {
#else
    if (queue->receivedDataPackets == queue->bufferDataPackets) {
#endif
        // We've received a full frame with no need for FEC.
        return 0;
    }

    reed_solomon* rs = NULL;
    unsigned char** packets = calloc(totalPackets, sizeof(unsigned char*));
    unsigned char* marks = calloc(totalPackets, sizeof(unsigned char));
    if (packets == NULL || marks == NULL) {
        ret = -2;
        goto cleanup;
    }

    rs = reed_solomon_new(queue->bufferDataPackets, queue->bufferParityPackets);

    // This could happen in an OOM condition, but it could also mean the FEC data
    // that we fed to reed_solomon_new() is bogus, so we'll assert to get a better look.
    LC_ASSERT(rs != NULL);
    if (rs == NULL) {
        ret = -3;
        goto cleanup;
    }

    memset(marks, 1, sizeof(char) * (totalPackets));

    int receiveSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    int packetBufferSize = receiveSize + sizeof(RTPV_QUEUE_ENTRY);

    // Every shard in an FEC block is the same size on the wire, except for the
    // final data packet of the frame which may be shorter. The host is allowed
    // to send smaller packets than we requested, so recovered packets must use
    // the size we actually observed rather than our requested packet size.
    int recoveredPacketLength = 0;

#ifdef FEC_VALIDATION_MODE
    // Choose a packet to drop
    unsigned int dropIndex = rand() % queue->bufferDataPackets;
    PRTP_PACKET droppedRtpPacket = NULL;
    int droppedRtpPacketLength = 0;
#endif

    PRTPV_QUEUE_ENTRY entry = queue->pendingFecBlockList.head;
    while (entry != NULL) {
        unsigned int index = U16(entry->packet->sequenceNumber - queue->bufferLowestSequenceNumber);

        if (entry->length > recoveredPacketLength) {
            recoveredPacketLength = entry->length;
        }

#ifdef FEC_VALIDATION_MODE
        if (index == dropIndex) {
            // If this was the drop choice, remember the original contents
            // and "drop" it.
            droppedRtpPacket = entry->packet;
            droppedRtpPacketLength = entry->length;
            entry = entry->next;
            continue;
        }
#endif

        // We should never have duplicate packets enqueued
        LC_ASSERT(packets[index] == NULL);
        LC_ASSERT(marks[index] != 0);

        packets[index] = (unsigned char*) entry->packet;
        marks[index] = 0;

        //Set padding to zero
        if (entry->length < receiveSize) {
            memset(&packets[index][entry->length], 0, receiveSize - entry->length);
        }

        entry = entry->next;
    }

    unsigned int i;
    for (i = 0; i < totalPackets; i++) {
        if (marks[i]) {
            packets[i] = malloc(packetBufferSize);
            if (packets[i] == NULL) {
                ret = -4;
                goto cleanup_packets;
            }
        }
    }

    ret = reed_solomon_decode(rs, packets, marks, totalPackets, receiveSize);

    // We should always provide enough parity to recover the missing data successfully.
    // If this fails, something is probably wrong with our FEC state.
    LC_ASSERT(ret == 0);

    if (queue->bufferDataPackets != queue->receivedDataPackets) {
#ifdef FEC_VERBOSE
        Limelog("Recovered %d video data shards from frame %d\n",
                queue->bufferDataPackets - queue->receivedDataPackets,
                queue->currentFrameNumber);
#endif

        // Report the final FEC status if we needed to perform a recovery
        reportFinalFrameFecStatus(queue);
    }

cleanup_packets:
    for (i = 0; i < totalPackets; i++) {
        if (marks[i]) {
            // Only submit frame data, not FEC packets
            if (ret == 0 && i < queue->bufferDataPackets) {
                PRTPV_QUEUE_ENTRY queueEntry = (PRTPV_QUEUE_ENTRY)&packets[i][receiveSize];
                PRTP_PACKET rtpPacket = (PRTP_PACKET) packets[i];
                rtpPacket->sequenceNumber = U16(i + queue->bufferLowestSequenceNumber);
                rtpPacket->header = queue->pendingFecBlockList.head->packet->header;
                rtpPacket->timestamp = queue->pendingFecBlockList.head->packet->timestamp;
                rtpPacket->ssrc = queue->pendingFecBlockList.head->packet->ssrc;

                int dataOffset = sizeof(*rtpPacket);
                if (rtpPacket->header & FLAG_EXTENSION) {
                    dataOffset += 4; // 2 additional fields
                }

                PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(((char*)rtpPacket) + dataOffset);
                nvPacket->frameIndex = queue->currentFrameNumber;
                nvPacket->multiFecBlocks =
                        ((queue->multiFecLastBlockNumber << 2) | queue->multiFecCurrentBlockNumber) << 4;
                // TODO: nvPacket->multiFecFlags?

#ifdef FEC_VALIDATION_MODE
                if (i == dropIndex && droppedRtpPacket != NULL) {
                    // Check the packet contents if this was our known drop
                    PNV_VIDEO_PACKET droppedNvPacket = (PNV_VIDEO_PACKET)(((char*)droppedRtpPacket) + dataOffset);
                    int droppedDataLength = droppedRtpPacketLength - dataOffset - sizeof(*nvPacket);
                    int recoveredDataLength = recoveredPacketLength - dataOffset - sizeof(*nvPacket);
                    int j;
                    int recoveryErrors = 0;

                    LC_ASSERT_VT(droppedDataLength <= recoveredDataLength);
                    LC_ASSERT_VT(droppedDataLength == recoveredDataLength || (nvPacket->flags & FLAG_EOF));

                    // Check all NV_VIDEO_PACKET fields except FEC stuff which differs in the recovered packet
                    LC_ASSERT_VT(nvPacket->flags == droppedNvPacket->flags);
                    LC_ASSERT_VT(nvPacket->extraFlags == droppedNvPacket->extraFlags);
                    LC_ASSERT_VT(nvPacket->frameIndex == droppedNvPacket->frameIndex);
                    LC_ASSERT_VT(nvPacket->streamPacketIndex == droppedNvPacket->streamPacketIndex);
                    LC_ASSERT_VT(nvPacket->multiFecBlocks == droppedNvPacket->multiFecBlocks);

                    // Check the data itself - use memcmp() and only loop if an error is detected
                    if (memcmp(nvPacket + 1, droppedNvPacket + 1, droppedDataLength)) {
                        unsigned char* actualData = (unsigned char*)(nvPacket + 1);
                        unsigned char* expectedData = (unsigned char*)(droppedNvPacket + 1);
                        for (j = 0; j < droppedDataLength; j++) {
                            if (actualData[j] != expectedData[j]) {
                                Limelog("Recovery error at %d: expected 0x%02x, actual 0x%02x\n",
                                        j, expectedData[j], actualData[j]);
                                recoveryErrors++;
                            }
                        }
                    }

                    // If this packet is at the end of the frame, the remaining data should be zeros.
                    for (j = droppedDataLength; j < recoveredDataLength; j++) {
                        unsigned char* actualData = (unsigned char*)(nvPacket + 1);
                        if (actualData[j] != 0) {
                            Limelog("Recovery error at %d: expected 0x00, actual 0x%02x\n",
                                    j, actualData[j]);
                            recoveryErrors++;
                        }
                    }

                    LC_ASSERT_VT(recoveryErrors == 0);

                    // This drop was fake, so we don't want to actually submit it to the depacketizer.
                    // It will get confused because it's already seen this packet before.
                    free(packets[i]);
                    continue;
                }
#endif

                // Do some rudamentary checks to see that the recovered packet is sane.
                // In some cases (4K 30 FPS 80 Mbps), we seem to get some odd failures
                // here in rare cases where FEC recovery is required. I'm unsure if it
                // is our bug, NVIDIA's, or something else, but we don't want the corrupt
                // packet to by ingested by our depacketizer (or worse, the decoder).
                if (i == 0 && !(nvPacket->flags & FLAG_SOF)) {
                    PACKET_RECOVERY_FAILURE();
                }
                if (i == queue->bufferDataPackets - 1 && !(nvPacket->flags & FLAG_EOF)) {
                    PACKET_RECOVERY_FAILURE();
                }
                if (i > 0 && i < queue->bufferDataPackets - 1 && !(nvPacket->flags & FLAG_CONTAINS_PIC_DATA)) {
                    PACKET_RECOVERY_FAILURE();
                }
                if (nvPacket->flags & ~(FLAG_SOF | FLAG_EOF | FLAG_CONTAINS_PIC_DATA)) {
                    PACKET_RECOVERY_FAILURE();
                }

                // FEC recovered frames may have extra zero padding at the end. This is
                // fine per H.264 Annex B which states trailing zero bytes must be
                // discarded by decoders. It's not safe to strip all zero padding because
                // it may be a legitimate part of the H.264 bytestream.

                LC_ASSERT(isBefore16(rtpPacket->sequenceNumber, queue->bufferFirstParitySequenceNumber));
                queuePacket(queue, queueEntry, rtpPacket, recoveredPacketLength, false, true);
            } else if (packets[i] != NULL) {
                free(packets[i]);
            }
        }
    }

cleanup:
    reed_solomon_release(rs);

    if (packets != NULL)
        free(packets);

    if (marks != NULL)
        free(marks);

    return ret;
}

// Only needed when the receive order differs from wire sequence order. The
// 10-bit data-shard count limits this table to 1023 entries (8 KiB on 64-bit).
// Indexing relative to the block base also handles 16-bit sequence wrap.
static void stageReorderedFecBlock(PRTP_VIDEO_QUEUE queue) {
    PRTPV_QUEUE_ENTRY ordered[1023];
    LC_ASSERT(queue->bufferDataPackets <= 1023);
    memset(ordered, 0, queue->bufferDataPackets * sizeof(ordered[0]));

    while (queue->pendingFecBlockList.head != NULL) {
        PRTPV_QUEUE_ENTRY entry = queue->pendingFecBlockList.head;
        removeEntryFromList(&queue->pendingFecBlockList, entry);
        if (entry->isParity) {
            free(entry->packet);
        }
        else {
            unsigned int index = U16(entry->packet->sequenceNumber - queue->bufferLowestSequenceNumber);
            // Admission/recovery bounds data to this block and rejects duplicates.
            LC_ASSERT(index < queue->bufferDataPackets);
            LC_ASSERT(ordered[index] == NULL);
            ordered[index] = entry;
        }
    }

    for (unsigned int i = 0; i < queue->bufferDataPackets; i++) {
        if (ordered[i] != NULL) {
            ordered[i]->receiveTimeUs = queue->bufferFirstRecvTimeUs;
            insertEntryIntoList(&queue->completedFecBlockList, ordered[i]);
        }
    }
}

static void stageCompleteFecBlock(PRTP_VIDEO_QUEUE queue) {
    unsigned int nextSeqNum = queue->bufferLowestSequenceNumber;
    LC_ASSERT(queue->bufferFirstRecvTimeUs != 0);

    while (queue->pendingFecBlockList.head != NULL) {
        PRTPV_QUEUE_ENTRY entry = queue->pendingFecBlockList.head;
        if (entry->isParity) {
            removeEntryFromList(&queue->pendingFecBlockList, entry);
            free(entry->packet);
            continue;
        }

        // Keep the ordered path linear without initializing a sorting table.
        // Re-scanning the list for each reordered shard was quadratic for large
        // unprotected PyroWave blocks (up to 1023 data shards).
        if (entry->packet->sequenceNumber != nextSeqNum) {
            stageReorderedFecBlock(queue);
            return;
        }

        removeEntryFromList(&queue->pendingFecBlockList, entry);
        // Use one receive timestamp per block, as for recovered/reordered data.
        entry->receiveTimeUs = queue->bufferFirstRecvTimeUs;
        insertEntryIntoList(&queue->completedFecBlockList, entry);
        nextSeqNum = U16(nextSeqNum + 1);
    }
}

static void submitCompletedFrame(PRTP_VIDEO_QUEUE queue) {
    while (queue->completedFecBlockList.count > 0) {
        PRTPV_QUEUE_ENTRY entry = queue->completedFecBlockList.head;

        // Parity packets should have been removed by stageCompleteFecBlock()
        LC_ASSERT(!entry->isParity);

        // Submit this packet for decoding. It will own freeing the entry now.
        removeEntryFromList(&queue->completedFecBlockList, entry);
        queueRtpPacket(entry);
    }
}

// PyroWave frames are intra-only and the decoder can reconstruct a frame from the
// records that arrived, so an FEC block that can no longer complete is delivered
// anyway: every missing data packet is replaced by a zero-filled packet that the
// depacketizer passes on as BUFFER_TYPE_LOST. Returns false when that isn't
// possible (other codecs, the frame's first packet with the frame header and
// PyroWave sequence header is missing, or out of memory); the caller then drops
// the block as before.
static bool completeBlockWithLostPackets(PRTP_VIDEO_QUEUE queue, const char* reason) {
    PRTPV_QUEUE_ENTRY reference = NULL;
    PRTPV_QUEUE_ENTRY entry;
    bool* present;
    unsigned int i;

    if (!(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE)) {
        return false;
    }

    present = calloc(queue->bufferDataPackets, sizeof(bool));
    if (present == NULL) {
        return false;
    }

    for (entry = queue->pendingFecBlockList.head; entry != NULL; entry = entry->next) {
        if (!entry->isParity) {
            present[U16(entry->packet->sequenceNumber - queue->bufferLowestSequenceNumber)] = true;
            reference = entry;
        }
    }

    if (reference == NULL || (queue->multiFecCurrentBlockNumber == 0 && !present[0])) {
        free(present);
        return false;
    }

    int dataOffset = sizeof(*reference->packet);
    if (reference->packet->header & FLAG_EXTENSION) {
        dataOffset += 4; // 2 additional fields
    }

    // Stream packet indices count up with the sequence numbers within a block
    PNV_VIDEO_PACKET referenceNvPacket = (PNV_VIDEO_PACKET)(((char*)reference->packet) + dataOffset);
    unsigned int referenceIndex = U16(reference->packet->sequenceNumber - queue->bufferLowestSequenceNumber);
    uint32_t firstStreamPacketIndex = (referenceNvPacket->streamPacketIndex >> 8) - referenceIndex;

    int receiveSize = StreamConfig.packetSize + MAX_RTP_HEADER_SIZE;
    int packetBufferSize = receiveSize + sizeof(RTPV_QUEUE_ENTRY);
    unsigned int lostPackets = 0;

    for (i = 0; i < queue->bufferDataPackets; i++) {
        if (present[i]) {
            continue;
        }

        char* buffer = calloc(1, packetBufferSize);
        if (buffer == NULL) {
            // The zero-filled packets already queued stay with the block and are
            // purged with it.
            free(present);
            return false;
        }

        PRTP_PACKET rtpPacket = (PRTP_PACKET)buffer;
        rtpPacket->header = reference->packet->header;
        rtpPacket->packetType = reference->packet->packetType;
        rtpPacket->sequenceNumber = U16(queue->bufferLowestSequenceNumber + i);
        rtpPacket->timestamp = reference->packet->timestamp;
        rtpPacket->ssrc = reference->packet->ssrc;

        PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(buffer + dataOffset);
        nvPacket->streamPacketIndex = U24(firstStreamPacketIndex + i) << 8;
        nvPacket->frameIndex = queue->currentFrameNumber;
        // Sunshine marks the first and last packet of every FEC block
        nvPacket->flags = FLAG_CONTAINS_PIC_DATA;
        if (i == 0) {
            nvPacket->flags |= FLAG_SOF;
        }
        if (i == queue->bufferDataPackets - 1) {
            nvPacket->flags |= FLAG_EOF;
        }
        nvPacket->multiFecFlags = referenceNvPacket->multiFecFlags;
        nvPacket->multiFecBlocks = referenceNvPacket->multiFecBlocks;
        nvPacket->fecInfo = referenceNvPacket->fecInfo;

        PRTPV_QUEUE_ENTRY lostEntry = (PRTPV_QUEUE_ENTRY)&buffer[receiveSize];
        lostEntry->packet = rtpPacket;
        lostEntry->length = StreamConfig.packetSize + dataOffset;
        lostEntry->isParity = false;
        lostEntry->isLost = true;
        lostEntry->prev = NULL;
        lostEntry->next = NULL;
        lostEntry->presentationTimeUs = reference->presentationTimeUs;
        lostEntry->rtpTimestamp = reference->rtpTimestamp;
        insertEntryIntoList(&queue->pendingFecBlockList, lostEntry);
        lostPackets++;
    }

    free(present);

    Limelog("Delivering frame %u (block %d of %d) without %u of %u data packets (%s)\n",
            queue->currentFrameNumber, queue->multiFecCurrentBlockNumber + 1,
            queue->multiFecLastBlockNumber + 1, lostPackets, queue->bufferDataPackets, reason);

    stageCompleteFecBlock(queue);
    LC_ASSERT(queue->pendingFecBlockList.count == 0);
    return true;
}

// Never shorten critical-data recovery. The record-framing header announces
// the exact leading packet count required by the decoder. Earlier blocks are
// staged in order; the pending final block can still contain reordered packets.
static bool hasCompletePyroWaveCriticalData(PRTP_VIDEO_QUEUE queue) {
    PRTPV_QUEUE_ENTRY first = queue->completedFecBlockList.head;
    PRTPV_QUEUE_ENTRY entry;
    unsigned int criticalPackets, remaining, received;
    int dataOffset;
    PNV_VIDEO_PACKET videoPacket;
    const unsigned char* header;

    if (first == NULL) {
        if (queue->multiFecCurrentBlockNumber != 0) {
            return false;
        }
        for (entry = queue->pendingFecBlockList.head; entry != NULL; entry = entry->next) {
            if (!entry->isParity && entry->packet->sequenceNumber == queue->bufferLowestSequenceNumber) {
                first = entry;
                break;
            }
        }
    }
    if (first == NULL || first->isLost) {
        return false;
    }

    dataOffset = sizeof(RTP_PACKET) + ((first->packet->header & FLAG_EXTENSION) ? 4 : 0);
    if (first->length < dataOffset + (int)sizeof(NV_VIDEO_PACKET) + 8) {
        return false;
    }
    videoPacket = (PNV_VIDEO_PACKET)(((char*)first->packet) + dataOffset);
    header = (const unsigned char*)(videoPacket + 1);
    if (!(videoPacket->extraFlags & NV_VIDEO_PACKET_EXTRA_FLAG_PYROWAVE_RECORD_START) || header[0] != 0x01) {
        return false;
    }
    criticalPackets = header[6] | ((unsigned int)header[7] << 8);
    if (criticalPackets == 0) {
        return false;
    }

    remaining = criticalPackets;
    for (entry = queue->completedFecBlockList.head; entry != NULL; entry = entry->next) {
        if (entry->isLost) {
            return false;
        }
        if (--remaining == 0) {
            return true;
        }
    }
    if (remaining > queue->bufferDataPackets) {
        return false;
    }
    received = 0;
    for (entry = queue->pendingFecBlockList.head; entry != NULL; entry = entry->next) {
        if (!entry->isParity && !entry->isLost &&
                U16(entry->packet->sequenceNumber - queue->bufferLowestSequenceNumber) < remaining) {
            received++;
        }
    }
    // queuePacket() rejects duplicates, so every required prefix index is
    // present when the count matches, regardless of arrival order.
    return received == remaining;
}

uint64_t RtpvGetPendingFrameDeadlineUs(PRTP_VIDEO_QUEUE queue) {
    return queue->pendingFrameDeadlineUs;
}

bool RtpvPendingFrameDeadlineIsPrecise(PRTP_VIDEO_QUEUE queue) {
    return queue->pendingFrameDeadlineUs != 0 && queue->pendingFrameDeadlinePrecise;
}

bool RtpvExpirePendingFrame(PRTP_VIDEO_QUEUE queue, uint64_t nowUs) {
    if (queue->pendingFrameDeadlineUs == 0 || nowUs < queue->pendingFrameDeadlineUs) {
        return false;
    }
    // An unsafe/unknown critical prefix falls back to boundary-based delivery.
    // A subsequently received unique packet will arm another silence interval.
    queue->pendingFrameDeadlineUs = 0;
    if (!(NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) ||
            queue->pendingFecBlockList.count == 0 || queue->bufferParityPackets != 0 ||
            queue->multiFecCurrentBlockNumber != queue->multiFecLastBlockNumber ||
            !hasCompletePyroWaveCriticalData(queue)) {
        return false;
    }

    bool tailLost = queue->receivedHighestSequenceNumber != queue->bufferHighestSequenceNumber;
    reportFinalFrameFecStatus(queue);
    if (!completeBlockWithLostPackets(queue, queue->pendingFrameDeadlinePrecise ?
                                      (tailLost ? "on-time deadline, tail lost" : "on-time deadline") :
                                      (tailLost ? "tail silence" : "packet silence"))) {
        return false;
    }
    submitCompletedFrame(queue);
    queue->currentFrameNumber++;
    queue->multiFecCurrentBlockNumber = 0;
    return true;
}

uint32_t RtpvGetCurrentFrameNumber(PRTP_VIDEO_QUEUE queue) {
    return queue->currentFrameNumber;
}

int RtpvAddPacket(PRTP_VIDEO_QUEUE queue, PRTP_PACKET packet, int length, PRTPV_QUEUE_ENTRY packetEntry) {
    // Packets behind the sequence window are rejected below, once the frame index is known:
    // a frame strictly ahead of the current one must be allowed to move the window. The
    // window base comes from whichever packet reinitialised the block, so one forged
    // datagram with a plausible frame and a far-ahead sequence number used to park it
    // 32768 packets ahead of the host and silence every genuine packet until the host
    // caught up (C29-01).
    bool behindWindow = isBefore16(packet->sequenceNumber, queue->nextContiguousSequenceNumber);

    // FLAG_EXTENSION is required for all supported versions of GFE.
    LC_ASSERT_VT(packet->header & FLAG_EXTENSION);

    int dataOffset = sizeof(*packet);
    if (packet->header & FLAG_EXTENSION) {
        dataOffset += 4; // 2 additional fields
    }

    if (length < dataOffset + (int)sizeof(NV_VIDEO_PACKET)) {
        // Reject packets that are too small to fit a NV_VIDEO_PACKET header
        return RTPF_RET_REJECTED;
    }

    PNV_VIDEO_PACKET nvPacket = (PNV_VIDEO_PACKET)(((char*)packet) + dataOffset);

    nvPacket->streamPacketIndex = LE32(nvPacket->streamPacketIndex);
    nvPacket->frameIndex = LE32(nvPacket->frameIndex);
    nvPacket->fecInfo = LE32(nvPacket->fecInfo);

#ifndef LC_FUZZING
    if (isBefore32(nvPacket->frameIndex, queue->currentFrameNumber)) {
        // Reject frames behind our current frame number. Frames two or more behind show the
        // host still producing below the current one, so the far-ahead bound must not keep
        // growing from the block that moved us ahead of them (C28-02); one-frame-late tails
        // of the just-completed frame inside a drained backlog keep the stall credit.
        if (queue->advanceBaseTimeUs != 0 && U32(queue->currentFrameNumber - nvPacket->frameIndex) > 1) {
            queue->advanceBaseTimeUs = PltGetMicroseconds();
        }
        return RTPF_RET_REJECTED;
    }
    if (!isFrameAdvancePlausible(queue, nvPacket->frameIndex)) {
        // Reject frames implausibly far ahead of it (nothing below has run yet)
        atomic_fetch_add_explicit(&queue->stats.packetCountInvalid, 1, memory_order_relaxed);
        return RTPF_RET_REJECTED;
    }
#endif

    if (behindWindow && !isBefore32(queue->currentFrameNumber, nvPacket->frameIndex)) {
        // Behind the window with a frame at or behind the current one: a late or duplicate
        // packet. A frame strictly ahead means the host has moved past the window we are
        // parked on (a forged base, or a loss longer than 32768 packets): it reinitialises
        // the queue below like any other new frame (C29-01).
        return RTPF_RET_REJECTED;
    }

    uint32_t fecIndex = (nvPacket->fecInfo & 0x3FF000) >> 12;
    uint8_t fecCurrentBlockNumber = (nvPacket->multiFecBlocks >> 4) & 0x3;

    if (nvPacket->frameIndex == queue->currentFrameNumber && fecCurrentBlockNumber < queue->multiFecCurrentBlockNumber) {
        // Reject FEC blocks behind our current block number
        return RTPF_RET_REJECTED;
    }

    uint32_t bufferDataPackets = (nvPacket->fecInfo & 0xFFC00000) >> 22;
    uint32_t fecPercentage = (nvPacket->fecInfo & 0xFF0) >> 4;
    uint32_t bufferParityPackets = (bufferDataPackets * fecPercentage + 99) / 100;
    // Upstream rejects a block of more than RS8_DATA_SHARDS_MAX shards here (7e101c2). This
    // fork keeps such a block and ignores its parity instead (see below): a large PyroWave
    // frame is still worth delivering without FEC.

    // Reinitialize the queue if it's empty after a frame delivery or
    // if we can't finish a frame before receiving the next one.
    if (queue->pendingFecBlockList.count == 0 || queue->currentFrameNumber != nvPacket->frameIndex ||
            queue->multiFecCurrentBlockNumber != fecCurrentBlockNumber) {
        queue->pendingFrameDeadlineUs = 0;
        queue->onTimeDeadlineQueried = false;
        if (queue->pendingFecBlockList.count != 0) {
            // Report the final status of the FEC queue before dropping this frame
            reportFinalFrameFecStatus(queue);

            // PyroWave: once the next block of this frame or the next frame starts, the
            // incomplete block is delivered with its missing packets zero-filled. That
            // only works for the frame's last block when the next frame starts, since a
            // block that never arrived at all has no packet count to fill.
            bool nextBlockOfFrame = queue->currentFrameNumber == nvPacket->frameIndex &&
                                    fecCurrentBlockNumber == queue->multiFecCurrentBlockNumber + 1;
            bool lastBlockOfFrame = queue->currentFrameNumber != nvPacket->frameIndex &&
                                    queue->multiFecCurrentBlockNumber == queue->multiFecLastBlockNumber;
            if ((nextBlockOfFrame || lastBlockOfFrame) && completeBlockWithLostPackets(queue, "next boundary")) {
                if (nextBlockOfFrame) {
                    queue->multiFecCurrentBlockNumber++;
                }
                else {
                    submitCompletedFrame(queue);
                    LC_ASSERT(queue->completedFecBlockList.count == 0);
                    queue->currentFrameNumber++;
                    queue->multiFecCurrentBlockNumber = 0;
                }
            }
            else if (queue->multiFecLastBlockNumber != 0) {
                Limelog("Unrecoverable frame %d (block %d of %d): %d+%d=%d received < %d needed\n",
                        queue->currentFrameNumber, queue->multiFecCurrentBlockNumber+1,
                        queue->multiFecLastBlockNumber+1,
                        queue->receivedDataPackets,
                        queue->receivedParityPackets,
                        queue->pendingFecBlockList.count,
                        queue->bufferDataPackets);

                // If we just missed a block of this frame rather than the whole thing,
                // we must manually advance the queue to the next frame. Parsing this
                // frame further is not possible.
                if (queue->currentFrameNumber == nvPacket->frameIndex) {
                    // Discard any unsubmitted buffers from the previous frame
                    purgeListEntries(&queue->pendingFecBlockList);
                    purgeListEntries(&queue->completedFecBlockList);

                    // Notify the host of the loss of this frame
                    if (!queue->reportedLostFrame) {
                        notifyFrameLost(queue->currentFrameNumber, false);
                    }

                    // NB: We reset reportedLostFrame here because we don't want to suppress
                    // the reporting of the _next_ frame if it's lost.
                    queue->currentFrameNumber++;
                    queue->multiFecCurrentBlockNumber = 0;
                    queue->reportedLostFrame = false;
                    return RTPF_RET_REJECTED;
                }
            }
            else {
                Limelog("Unrecoverable frame %d: %d+%d=%d received < %d needed\n",
                        queue->currentFrameNumber, queue->receivedDataPackets,
                        queue->receivedParityPackets,
                        queue->pendingFecBlockList.count,
                        queue->bufferDataPackets);
            }
        }

        // We must either start on the current FEC block number for the current frame,
        // or block 0 of a new frame.
        uint8_t expectedFecBlockNumber = (queue->currentFrameNumber == nvPacket->frameIndex ? queue->multiFecCurrentBlockNumber : 0);
        if (fecCurrentBlockNumber != expectedFecBlockNumber) {
            // Report the final status of the FEC queue before dropping this frame
            reportFinalFrameFecStatus(queue);

            Limelog("Unrecoverable frame %d: lost FEC blocks %d to %d\n",
                    nvPacket->frameIndex,
                    expectedFecBlockNumber + 1,
                    fecCurrentBlockNumber);

            // Discard any unsubmitted buffers from the previous frame
            purgeListEntries(&queue->pendingFecBlockList);
            purgeListEntries(&queue->completedFecBlockList);

            // Notify the host of the loss of this frame
            if (!queue->reportedLostFrame) {
                notifyFrameLost(nvPacket->frameIndex, false);
            }

            // We dropped a block of this frame, so we must skip to the next one.
            //
            // NB: We reset reportedLostFrame here because we don't want to suppress
            // the reporting of the _next_ frame if it's lost.
            queue->currentFrameNumber = nvPacket->frameIndex + 1;
            queue->multiFecCurrentBlockNumber = 0;
            queue->reportedLostFrame = false;
            return RTPF_RET_REJECTED;
        }

        // Discard any pending buffers from the previous FEC block
        purgeListEntries(&queue->pendingFecBlockList);

        // Discard any completed FEC blocks from the previous frame
        if (queue->currentFrameNumber != nvPacket->frameIndex) {
            purgeListEntries(&queue->completedFecBlockList);
        }

        // If the frame numbers are not contiguous, the network dropped an entire frame.
        // The check here looks weird, but that's because we increment the frame number
        // after successfully processing a frame.
        if (queue->currentFrameNumber != nvPacket->frameIndex) {
            LC_ASSERT_VT(isBefore32(queue->currentFrameNumber, nvPacket->frameIndex));

            // If the frame immediately preceding this one was lost, we may have already
            // reported it using our speculative RFI logic. Don't report it again.
            if (queue->currentFrameNumber + 1 != nvPacket->frameIndex || !queue->reportedLostFrame) {
                // NB: We only have to notify for the most recent lost frame, since
                // the depacketizer will report the RFI range starting at the last
                // frame it saw.
                notifyFrameLost(nvPacket->frameIndex - 1, false);
            }
        }

        queue->bufferFirstRecvTimeUs = PltGetMicroseconds();
        updateFrameAdvanceOrigin(queue, nvPacket->frameIndex, queue->bufferFirstRecvTimeUs);
        queue->currentFrameNumber = nvPacket->frameIndex;

        // Tell the control stream logic about this frame, even if we don't end up
        // being able to reconstruct a full frame from it.
        connectionSawFrame(queue->currentFrameNumber);

        queue->bufferLowestSequenceNumber = U16(packet->sequenceNumber - fecIndex);
        queue->nextContiguousSequenceNumber = queue->bufferLowestSequenceNumber;
        queue->receivedDataPackets = 0;
        queue->receivedParityPackets = 0;
        queue->receivedHighestSequenceNumber = 0;
        queue->missingPackets = 0;
        memset(queue->receivedBitmap, 0, sizeof(queue->receivedBitmap));
        queue->reportedLostFrame = false;
        queue->bufferDataPackets = bufferDataPackets;
        queue->fecPercentage = fecPercentage;
        queue->bufferParityPackets = bufferParityPackets;
        queue->bufferFirstParitySequenceNumber = U16(queue->bufferLowestSequenceNumber + queue->bufferDataPackets);
        queue->bufferHighestSequenceNumber = U16(queue->bufferFirstParitySequenceNumber + queue->bufferParityPackets - 1);
        queue->multiFecCurrentBlockNumber = fecCurrentBlockNumber;
        queue->multiFecLastBlockNumber = (nvPacket->multiFecBlocks >> 6) & 0x3;

        // nanors refuses more than RS8_DATA_SHARDS_MAX shards per block, so parity for a
        // larger block can never recover anything. Decide that once here rather than
        // allocating and failing reed_solomon_new() for every parity packet (and
        // asserting on it in debug builds): treat the block as unprotected, which
        // rejects its parity shards as above the window.
        if (queue->bufferParityPackets != 0 &&
                queue->bufferDataPackets + queue->bufferParityPackets > RS8_DATA_SHARDS_MAX) {
            Limelog("Frame %u: %u+%u shards exceed the %u-shard FEC limit; ignoring its parity\n",
                    queue->currentFrameNumber, queue->bufferDataPackets, queue->bufferParityPackets, RS8_DATA_SHARDS_MAX);
            queue->bufferParityPackets = 0;
            queue->bufferHighestSequenceNumber = U16(queue->bufferFirstParitySequenceNumber - 1);
        }

        atomic_fetch_add_explicit(&queue->stats.packetCountVideo, queue->bufferDataPackets, memory_order_relaxed);
        atomic_fetch_add_explicit(&queue->stats.packetCountFec, queue->bufferParityPackets, memory_order_relaxed);
    }

    // Reject packets above our FEC queue valid sequence number range
    if (isBefore16(queue->bufferHighestSequenceNumber, packet->sequenceNumber)) {
        return RTPF_RET_REJECTED;
    }

    LC_ASSERT_VT(!queue->fecPercentage || U16(packet->sequenceNumber - fecIndex) == queue->bufferLowestSequenceNumber);
    LC_ASSERT_VT((nvPacket->fecInfo & 0xFF0) >> 4 == queue->fecPercentage);
    LC_ASSERT_VT((nvPacket->fecInfo & 0xFFC00000) >> 22 == queue->bufferDataPackets);

    // Multi-block FEC details must remain the same within a single frame
    LC_ASSERT_VT(fecCurrentBlockNumber == queue->multiFecCurrentBlockNumber);
    LC_ASSERT_VT(((nvPacket->multiFecBlocks >> 6) & 0x3) == queue->multiFecLastBlockNumber);

    LC_ASSERT_VT(length - dataOffset <= StreamConfig.packetSize);
    if (!queuePacket(queue, packetEntry, packet, length, !isBefore16(packet->sequenceNumber, queue->bufferFirstParitySequenceNumber), false)) {
        return RTPF_RET_REJECTED;
    }
    else {
        // Update total missing packet count
        if (queue->pendingFecBlockList.count == 1) {
            // Initialize counts and highest seqnum on the first packet
            if (fecCurrentBlockNumber == 0 && frameStartCallback != NULL) {
                frameStartCallback(nvPacket->frameIndex, packet->timestamp);
            }
            LC_ASSERT(queue->missingPackets == 0);
            LC_ASSERT(queue->receivedHighestSequenceNumber == 0);
            queue->missingPackets += U16(packet->sequenceNumber - queue->bufferLowestSequenceNumber);
            queue->receivedHighestSequenceNumber = packet->sequenceNumber;
        }
        else if (isBefore16(queue->receivedHighestSequenceNumber, packet->sequenceNumber)) {
            // If we receive a packet above the highest sequence number,
            // adjust our missing packets count based on that new sequence number.
            queue->missingPackets += U16(packet->sequenceNumber - queue->receivedHighestSequenceNumber - 1);
            queue->receivedHighestSequenceNumber = packet->sequenceNumber;
        }
        else {
            // If we receive a packet behind the highest sequence number, but
            // queuePacket() accepted it, we must have received a missing packet.
            LC_ASSERT(queue->missingPackets > 0);
            queue->missingPackets--;
        }

        // We explicitly assert less-than because we know we received at least one packet (this one)
        LC_ASSERT(queue->missingPackets < queue->bufferDataPackets + queue->bufferParityPackets);

        if (isBefore16(packet->sequenceNumber, queue->bufferFirstParitySequenceNumber)) {
            queue->receivedDataPackets++;
            LC_ASSERT(queue->receivedDataPackets <= queue->bufferDataPackets);
        }
        else {
            queue->receivedParityPackets++;
            LC_ASSERT(queue->receivedParityPackets <= queue->bufferParityPackets);
        }

        if ((NegotiatedVideoFormat & VIDEO_FORMAT_MASK_PYROWAVE) && queue->bufferParityPackets == 0 &&
                queue->multiFecCurrentBlockNumber == queue->multiFecLastBlockNumber) {
            // With no parity, the highest valid sequence is the last data packet.
            // Once that actual packet (not just an EOF flag) has arrived, any
            // hole is interior and gets a short reorder interval. Until then
            // the tail may still be in flight, so wait out a host pacing gap.
            // This also handles reordering and 16-bit sequence wrap without
            // another state flag. Only accepted unique packets extend the
            // grace. Do not expire it here: a paused receive thread may still
            // have reordered data in the kernel socket queue to drain first.
            bool finalArrived = queue->receivedHighestSequenceNumber == queue->bufferHighestSequenceNumber;
            uint64_t nowUs = PltGetMicroseconds();
            if (!queue->onTimeDeadlineQueried) {
                queue->onTimeDeadlineQueried = true;
                queue->onTimeDeadlineUs = reassemblyDeadlineCallback != NULL ?
                    reassemblyDeadlineCallback(packet->timestamp) : 0;
            }
            queue->pendingFrameDeadlineUs = nowUs +
                (finalArrived ? PYROWAVE_PACKET_SILENCE_US : PYROWAVE_TAIL_SILENCE_US);
            queue->pendingFrameDeadlinePrecise = false;
            if (queue->onTimeDeadlineUs != 0) {
                uint64_t lateDeadlineUs = nowUs +
                    (finalArrived ? PYROWAVE_LATE_PACKET_SILENCE_US : PYROWAVE_LATE_TAIL_SILENCE_US);
                if (lateDeadlineUs < queue->onTimeDeadlineUs) {
                    lateDeadlineUs = queue->onTimeDeadlineUs;
                }
                if (lateDeadlineUs < queue->pendingFrameDeadlineUs) {
                    queue->pendingFrameDeadlineUs = lateDeadlineUs;
                    queue->pendingFrameDeadlinePrecise = true;
                }
            }
        }

        // Try to submit this frame. If we haven't received enough packets,
        // this will fail and we'll keep waiting.
        if (reconstructFrame(queue) == 0) {
            queue->pendingFrameDeadlineUs = 0;
            // Stage the complete FEC block for use once reassembly is complete
            stageCompleteFecBlock(queue);

            // stageCompleteFecBlock() should have consumed all pending FEC data
            LC_ASSERT(queue->pendingFecBlockList.head == NULL);
            LC_ASSERT(queue->pendingFecBlockList.tail == NULL);
            LC_ASSERT(queue->pendingFecBlockList.count == 0);

            // If we're not yet at the last FEC block for this frame, move on to the next block.
            // Otherwise, the frame is complete and we can move on to the next frame.
            if (queue->multiFecCurrentBlockNumber < queue->multiFecLastBlockNumber) {
                // Move on to the next FEC block for this frame
                queue->multiFecCurrentBlockNumber++;
            }
            else {
                // Submit all FEC blocks to the depacketizer
                submitCompletedFrame(queue);

                // submitCompletedFrame() should have consumed all completed FEC data
                LC_ASSERT(queue->completedFecBlockList.head == NULL);
                LC_ASSERT(queue->completedFecBlockList.tail == NULL);
                LC_ASSERT(queue->completedFecBlockList.count == 0);

                // Continue to the next frame
                queue->currentFrameNumber++;
                queue->multiFecCurrentBlockNumber = 0;
            }
        }

        return RTPF_RET_QUEUED;
    }
}

void RtpvGetStats(PRTP_VIDEO_QUEUE queue, PRTP_VIDEO_STATS stats) {
    if (stats == NULL) {
        return;
    }

    stats->packetCountVideo = atomic_load_explicit(&queue->stats.packetCountVideo, memory_order_relaxed);
    stats->packetCountFec = atomic_load_explicit(&queue->stats.packetCountFec, memory_order_relaxed);
    stats->packetCountFecRecovered = atomic_load_explicit(&queue->stats.packetCountFecRecovered, memory_order_relaxed);
    stats->packetCountFecFailed = atomic_load_explicit(&queue->stats.packetCountFecFailed, memory_order_relaxed);
    stats->packetCountOOS = atomic_load_explicit(&queue->stats.packetCountOOS, memory_order_relaxed);
    stats->packetCountInvalid = atomic_load_explicit(&queue->stats.packetCountInvalid, memory_order_relaxed);
    stats->packetCountFecInvalid = atomic_load_explicit(&queue->stats.packetCountFecInvalid, memory_order_relaxed);
    stats->byteCountReceived = atomic_load_explicit(&queue->stats.byteCountReceived, memory_order_relaxed);
}

