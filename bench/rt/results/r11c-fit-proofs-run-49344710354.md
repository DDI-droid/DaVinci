# R11c design-fit proofs, run 49344710354

Each line is one check of the merged LinkSender and Reassembler driven over real MsQuic or picoquic transport. Passes: plain (no shaping), rtt20 (20 ms), lossy (20 ms, order-preserving jitter 2 ms, 1% loss), reorder (plain jitter, datagram check only).

## msquic, ubuntu-24.04, x64

    FIT msquic [plain] sched PASS weights 1:2:4 share_error_pct=6.8/-1.2/-1.1 goodput_mbit=3542 event_added_p50_us=692 event_added_p99_us=1408 events_sent=68 events_delivered=68 event_units=268 data_units=137271 corrupt=0
    FIT msquic [plain] overtake PASS record_mib=128 events_before_end=109 late=0 event_p50_us=507 event_p99_us=1088 event_pick_lag_p50_us=5 event_pick_lag_p99_us=15 data_units_ahead_of_event_p50=0 data_units_ahead_of_event_p99=0 data_units_ahead_of_event_max=0 events_sent=134
    FIT msquic [plain] cap PASS cap_bytes=1048576 max_outstanding=1049338 goodput_mbit=3752 cap_over_rtt_mbit=76260 rtt_us=110
    FIT msquic [plain] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=2
    FIT msquic [plain] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=2.1 streams_opened=3
    FIT msquic [plain] max_streams PASS stream_limit_granted=4 sequential_streams_opened=81 cycles_completed=80 elapsed_ms=167
    FIT msquic [plain] datagram PASS max_datagram_bytes=1219 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT msquic [plain] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=28/28 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.6 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT msquic [plain] socket FAIL own_socket_api=none server_sees_client_address_natively=1 same_port_second_socket_bind_errno=98 probe_sent_from_quic_port=0 replies_reaching_our_socket=0/200
    FIT msquic [rtt20] sched PASS weights 1:2:4 share_error_pct=6.8/-1.1/-1.2 goodput_mbit=381 event_added_p50_us=11 event_added_p99_us=2869 events_sent=634 events_delivered=634 event_units=834 data_units=137271 corrupt=0
    FIT msquic [rtt20] overtake PASS record_mib=128 events_before_end=1329 late=0 event_p50_us=10068 event_p99_us=14954 event_pick_lag_p50_us=5 event_pick_lag_p99_us=16 data_units_ahead_of_event_p50=0 data_units_ahead_of_event_p99=0 data_units_ahead_of_event_max=0 events_sent=1358
    FIT msquic [rtt20] cap PASS cap_bytes=1048576 max_outstanding=1050154 goodput_mbit=379 cap_over_rtt_mbit=417 rtt_us=20112
    FIT msquic [rtt20] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=2
    FIT msquic [rtt20] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=78.3 streams_opened=3
    FIT msquic [rtt20] max_streams PASS stream_limit_granted=4 sequential_streams_opened=81 cycles_completed=80 elapsed_ms=1651
    FIT msquic [rtt20] datagram PASS max_datagram_bytes=1219 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT msquic [rtt20] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=109/109 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.6 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT msquic [rtt20] socket FAIL own_socket_api=none server_sees_client_address_natively=1 same_port_second_socket_bind_errno=98 probe_sent_from_quic_port=0 replies_reaching_our_socket=0/200
    FIT msquic [lossy] sched PASS weights 1:2:4 share_error_pct=6.2/-0.3/-1.4 goodput_mbit=67 event_added_p50_us=-318 event_added_p99_us=3155 events_sent=3632 events_delivered=3632 event_units=3832 data_units=137271 corrupt=0
    FIT msquic [lossy] overtake PASS record_mib=128 events_before_end=9062 late=0 event_p50_us=11515 event_p99_us=39251 event_pick_lag_p50_us=5 event_pick_lag_p99_us=15 data_units_ahead_of_event_p50=0 data_units_ahead_of_event_p99=0 data_units_ahead_of_event_max=0 events_sent=9139
    FIT msquic [lossy] cap PASS cap_bytes=1048576 max_outstanding=1051260 goodput_mbit=57 cap_over_rtt_mbit=356 rtt_us=23586
    FIT msquic [lossy] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=2
    FIT msquic [lossy] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=98.9 streams_opened=3
    FIT msquic [lossy] max_streams PASS stream_limit_granted=4 sequential_streams_opened=81 cycles_completed=80 elapsed_ms=2148
    FIT msquic [lossy] datagram PASS max_datagram_bytes=1219 sent=12000 received=10397 lost=1603 library_reported_lost=93 applied_latest=10397 stale_after_newer_dropped=0 oversize_refused=1
    FIT msquic [lossy] resume PASS killed_at_mib=28.8 records_exactly_once=12/12 events_exactly_once=543/543 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.7 remaining_at_kill_mib=43.2 stale_resume_ignored=1 resumes_applied=2
    FIT msquic [lossy] socket FAIL own_socket_api=none server_sees_client_address_natively=1 same_port_second_socket_bind_errno=98 probe_sent_from_quic_port=0 replies_reaching_our_socket=0/200
    FIT msquic [reorder] datagram PASS max_datagram_bytes=1187 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=9399 stale_after_newer_dropped=2601 oversize_refused=1

## msquic, ubuntu-24.04-arm

    FIT msquic [plain] sched PASS weights 1:2:4 share_error_pct=6.6/-1.4/-1.0 goodput_mbit=2924 event_added_p50_us=489 event_added_p99_us=1058 events_sent=83 events_delivered=83 event_units=283 data_units=137271 corrupt=0
    FIT msquic [plain] overtake PASS record_mib=128 events_before_end=127 late=0 event_p50_us=597 event_p99_us=1167 event_pick_lag_p50_us=6 event_pick_lag_p99_us=14 data_units_ahead_of_event_p50=0 data_units_ahead_of_event_p99=0 data_units_ahead_of_event_max=0 events_sent=151
    FIT msquic [plain] cap PASS cap_bytes=1048576 max_outstanding=1049338 goodput_mbit=3390 cap_over_rtt_mbit=59075 rtt_us=142
    FIT msquic [plain] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=2
    FIT msquic [plain] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=2.1 streams_opened=3
    FIT msquic [plain] max_streams PASS stream_limit_granted=4 sequential_streams_opened=81 cycles_completed=80 elapsed_ms=167
    FIT msquic [plain] datagram PASS max_datagram_bytes=1219 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT msquic [plain] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=28/28 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.5 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT msquic [plain] socket FAIL own_socket_api=none server_sees_client_address_natively=1 same_port_second_socket_bind_errno=98 probe_sent_from_quic_port=0 replies_reaching_our_socket=0/200
    FIT msquic [rtt20] sched PASS weights 1:2:4 share_error_pct=6.9/-1.0/-1.2 goodput_mbit=378 event_added_p50_us=19 event_added_p99_us=2587 events_sent=639 events_delivered=639 event_units=839 data_units=137271 corrupt=0
    FIT msquic [rtt20] overtake PASS record_mib=128 events_before_end=1350 late=0 event_p50_us=10089 event_p99_us=12146 event_pick_lag_p50_us=5 event_pick_lag_p99_us=12 data_units_ahead_of_event_p50=0 data_units_ahead_of_event_p99=0 data_units_ahead_of_event_max=0 events_sent=1375
    FIT msquic [rtt20] cap PASS cap_bytes=1048576 max_outstanding=1050154 goodput_mbit=378 cap_over_rtt_mbit=417 rtt_us=20138
    FIT msquic [rtt20] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=2
    FIT msquic [rtt20] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=80.2 streams_opened=3
    FIT msquic [rtt20] max_streams PASS stream_limit_granted=4 sequential_streams_opened=81 cycles_completed=80 elapsed_ms=1647
    FIT msquic [rtt20] datagram PASS max_datagram_bytes=1219 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT msquic [rtt20] resume PASS killed_at_mib=29.1 records_exactly_once=12/12 events_exactly_once=109/109 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.4 remaining_at_kill_mib=42.9 stale_resume_ignored=1 resumes_applied=2
    FIT msquic [rtt20] socket FAIL own_socket_api=none server_sees_client_address_natively=1 same_port_second_socket_bind_errno=98 probe_sent_from_quic_port=0 replies_reaching_our_socket=0/200
    FIT msquic [lossy] sched PASS weights 1:2:4 share_error_pct=6.2/-0.5/-1.3 goodput_mbit=69 event_added_p50_us=-444 event_added_p99_us=1303 events_sent=3503 events_delivered=3503 event_units=3703 data_units=137271 corrupt=0
    FIT msquic [lossy] overtake PASS record_mib=128 events_before_end=9873 late=0 event_p50_us=11494 event_p99_us=39869 event_pick_lag_p50_us=5 event_pick_lag_p99_us=11 data_units_ahead_of_event_p50=0 data_units_ahead_of_event_p99=0 data_units_ahead_of_event_max=0 events_sent=9951
    FIT msquic [lossy] cap PASS cap_bytes=1048576 max_outstanding=1052382 goodput_mbit=52 cap_over_rtt_mbit=360 rtt_us=23276
    FIT msquic [lossy] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=2
    FIT msquic [lossy] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=104.9 streams_opened=3
    FIT msquic [lossy] max_streams PASS stream_limit_granted=4 sequential_streams_opened=81 cycles_completed=80 elapsed_ms=2130
    FIT msquic [lossy] datagram PASS max_datagram_bytes=1219 sent=12000 received=3556 lost=8444 library_reported_lost=35 applied_latest=3556 stale_after_newer_dropped=0 oversize_refused=1
    FIT msquic [lossy] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=358/358 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.7 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT msquic [lossy] socket FAIL own_socket_api=none server_sees_client_address_natively=1 same_port_second_socket_bind_errno=98 probe_sent_from_quic_port=0 replies_reaching_our_socket=0/200
    FIT msquic [reorder] datagram PASS max_datagram_bytes=1187 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=9865 stale_after_newer_dropped=2135 oversize_refused=1

## picoquic, ubuntu-24.04, x64

    FIT picoquic [plain] sched PASS weights 1:2:4 share_error_pct=0.0/0.0/-0.0 goodput_mbit=975 event_added_p50_us=1251 event_added_p99_us=1692 events_sent=248 events_delivered=248 event_units=448 data_units=137271 corrupt=0
    FIT picoquic [plain] overtake PASS record_mib=128 events_before_end=375 late=0 event_p50_us=1334 event_p99_us=2052 event_pick_lag_p50_us=6 event_pick_lag_p99_us=9 data_units_ahead_of_event_p50=1 data_units_ahead_of_event_p99=1 data_units_ahead_of_event_max=1 events_sent=399
    FIT picoquic [plain] cap PASS cap_bytes=1048576 max_outstanding=598885 goodput_mbit=961 cap_over_rtt_mbit=524288 rtt_us=16
    FIT picoquic [plain] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=1
    FIT picoquic [plain] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=10.4 streams_opened=2
    FIT picoquic [plain] max_streams PASS stream_limit_granted=4 sequential_streams_opened=80 cycles_completed=80 elapsed_ms=178
    FIT picoquic [plain] datagram PASS max_datagram_bytes=1100 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT picoquic [plain] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=69/69 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.6 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT picoquic [plain] socket PASS own_socket_api=yes server_sees_client_address_natively=1 probe_sent_from_quic_port=1 stun_style_packets_received_on_quic_port=200/200 quic_connection_healthy=1
    FIT picoquic [rtt20] sched PASS weights 1:2:4 share_error_pct=0.0/0.0/-0.0 goodput_mbit=358 event_added_p50_us=23 event_added_p99_us=603 events_sent=676 events_delivered=676 event_units=876 data_units=137271 corrupt=0
    FIT picoquic [rtt20] overtake PASS record_mib=128 events_before_end=1398 late=0 event_p50_us=10051 event_p99_us=11544 event_pick_lag_p50_us=5 event_pick_lag_p99_us=623 data_units_ahead_of_event_p50=1 data_units_ahead_of_event_p99=1 data_units_ahead_of_event_max=1 events_sent=1422
    FIT picoquic [rtt20] cap PASS cap_bytes=1048576 max_outstanding=1049927 goodput_mbit=352 cap_over_rtt_mbit=419 rtt_us=20038
    FIT picoquic [rtt20] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=1
    FIT picoquic [rtt20] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=150.9 streams_opened=2
    FIT picoquic [rtt20] max_streams PASS stream_limit_granted=4 sequential_streams_opened=80 cycles_completed=80 elapsed_ms=2361
    FIT picoquic [rtt20] datagram PASS max_datagram_bytes=1100 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT picoquic [rtt20] resume PASS killed_at_mib=28.8 records_exactly_once=12/12 events_exactly_once=113/113 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.7 remaining_at_kill_mib=43.2 stale_resume_ignored=1 resumes_applied=2
    FIT picoquic [rtt20] socket PASS own_socket_api=yes server_sees_client_address_natively=1 probe_sent_from_quic_port=1 stun_style_packets_received_on_quic_port=200/200 quic_connection_healthy=1
    FIT picoquic [lossy] sched PASS weights 1:2:4 share_error_pct=0.1/0.1/-0.1 goodput_mbit=217 event_added_p50_us=-249 event_added_p99_us=-13631 events_sent=1115 events_delivered=1115 event_units=1315 data_units=137271 corrupt=0
    FIT picoquic [lossy] overtake PASS record_mib=128 events_before_end=1753 late=0 event_p50_us=11471 event_p99_us=35111 event_pick_lag_p50_us=5 event_pick_lag_p99_us=2215 data_units_ahead_of_event_p50=1 data_units_ahead_of_event_p99=1 data_units_ahead_of_event_max=1 events_sent=1814
    FIT picoquic [lossy] cap PASS cap_bytes=1048576 max_outstanding=1048847 goodput_mbit=273 cap_over_rtt_mbit=359 rtt_us=23364
    FIT picoquic [lossy] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=1
    FIT picoquic [lossy] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=164.9 streams_opened=2
    FIT picoquic [lossy] max_streams PASS stream_limit_granted=4 sequential_streams_opened=80 cycles_completed=80 elapsed_ms=3158
    FIT picoquic [lossy] datagram PASS max_datagram_bytes=1100 sent=12000 received=11868 lost=132 library_reported_lost=132 applied_latest=11868 stale_after_newer_dropped=0 oversize_refused=1
    FIT picoquic [lossy] resume PASS killed_at_mib=29.1 records_exactly_once=12/12 events_exactly_once=136/136 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.4 remaining_at_kill_mib=42.9 stale_resume_ignored=1 resumes_applied=2
    FIT picoquic [lossy] socket PASS own_socket_api=yes server_sees_client_address_natively=1 probe_sent_from_quic_port=1 stun_style_packets_received_on_quic_port=198/200 quic_connection_healthy=1
    FIT picoquic [reorder] datagram PASS max_datagram_bytes=1100 sent=12000 received=12000 lost=0 library_reported_lost=3617 applied_latest=10490 stale_after_newer_dropped=1510 oversize_refused=1

## picoquic, ubuntu-24.04-arm

    FIT picoquic [plain] sched PASS weights 1:2:4 share_error_pct=0.0/0.0/-0.0 goodput_mbit=730 event_added_p50_us=1498 event_added_p99_us=2181 events_sent=332 events_delivered=332 event_units=532 data_units=137271 corrupt=0
    FIT picoquic [plain] overtake PASS record_mib=128 events_before_end=453 late=0 event_p50_us=1517 event_p99_us=2292 event_pick_lag_p50_us=17 event_pick_lag_p99_us=137 data_units_ahead_of_event_p50=1 data_units_ahead_of_event_p99=1 data_units_ahead_of_event_max=1 events_sent=471
    FIT picoquic [plain] cap PASS cap_bytes=1048576 max_outstanding=597856 goodput_mbit=745 cap_over_rtt_mbit=279620 rtt_us=30
    FIT picoquic [plain] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=1
    FIT picoquic [plain] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=14.3 streams_opened=2
    FIT picoquic [plain] max_streams PASS stream_limit_granted=4 sequential_streams_opened=80 cycles_completed=80 elapsed_ms=181
    FIT picoquic [plain] datagram PASS max_datagram_bytes=1100 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT picoquic [plain] resume PASS killed_at_mib=28.8 records_exactly_once=12/12 events_exactly_once=97/97 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.7 remaining_at_kill_mib=43.2 stale_resume_ignored=1 resumes_applied=2
    FIT picoquic [plain] socket PASS own_socket_api=yes server_sees_client_address_natively=1 probe_sent_from_quic_port=1 stun_style_packets_received_on_quic_port=200/200 quic_connection_healthy=1
    FIT picoquic [rtt20] sched PASS weights 1:2:4 share_error_pct=0.0/0.0/-0.0 goodput_mbit=352 event_added_p50_us=44 event_added_p99_us=584 events_sent=687 events_delivered=687 event_units=887 data_units=137271 corrupt=0
    FIT picoquic [rtt20] overtake PASS record_mib=128 events_before_end=2650 late=0 event_p50_us=10060 event_p99_us=13021 event_pick_lag_p50_us=11 event_pick_lag_p99_us=1811 data_units_ahead_of_event_p50=1 data_units_ahead_of_event_p99=1 data_units_ahead_of_event_max=1 events_sent=2675
    FIT picoquic [rtt20] cap PASS cap_bytes=1048576 max_outstanding=1049863 goodput_mbit=186 cap_over_rtt_mbit=418 rtt_us=20046
    FIT picoquic [rtt20] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=1
    FIT picoquic [rtt20] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=149.1 streams_opened=2
    FIT picoquic [rtt20] max_streams PASS stream_limit_granted=4 sequential_streams_opened=80 cycles_completed=80 elapsed_ms=2363
    FIT picoquic [rtt20] datagram PASS max_datagram_bytes=1100 sent=12000 received=12000 lost=0 library_reported_lost=0 applied_latest=12000 stale_after_newer_dropped=0 oversize_refused=1
    FIT picoquic [rtt20] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=115/115 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.6 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT picoquic [rtt20] socket PASS own_socket_api=yes server_sees_client_address_natively=1 probe_sent_from_quic_port=1 stun_style_packets_received_on_quic_port=200/200 quic_connection_healthy=1
    FIT picoquic [lossy] sched PASS weights 1:2:4 share_error_pct=0.5/0.2/-0.2 goodput_mbit=185 event_added_p50_us=-259 event_added_p99_us=-11691 events_sent=1307 events_delivered=1307 event_units=1507 data_units=137271 corrupt=0
    FIT picoquic [lossy] overtake PASS record_mib=128 events_before_end=1646 late=0 event_p50_us=11469 event_p99_us=34633 event_pick_lag_p50_us=9 event_pick_lag_p99_us=1823 data_units_ahead_of_event_p50=1 data_units_ahead_of_event_p99=1 data_units_ahead_of_event_max=1 events_sent=1708
    FIT picoquic [lossy] cap PASS cap_bytes=1048576 max_outstanding=1050021 goodput_mbit=276 cap_over_rtt_mbit=364 rtt_us=23016
    FIT picoquic [lossy] reset_inband PASS record_before_complete=1 reset_reported=1 record_after_intact=1 stream_kept=1 streams_opened=1
    FIT picoquic [lossy] reset_stream PASS RESET_STREAM_reported=1 partial_bytes_before_reset_below_6MiB=1 next_record_on_new_stream_intact=1 reset_to_marker_ack_ms=168.1 streams_opened=2
    FIT picoquic [lossy] max_streams PASS stream_limit_granted=4 sequential_streams_opened=80 cycles_completed=80 elapsed_ms=2808
    FIT picoquic [lossy] datagram PASS max_datagram_bytes=1100 sent=12000 received=11893 lost=107 library_reported_lost=107 applied_latest=11893 stale_after_newer_dropped=0 oversize_refused=1
    FIT picoquic [lossy] resume PASS killed_at_mib=28.9 records_exactly_once=12/12 events_exactly_once=140/140 corrupt=0 reassembler_rejected=0 aborted=0 bytes_sent_after_resume_mib=44.6 remaining_at_kill_mib=43.1 stale_resume_ignored=1 resumes_applied=2
    FIT picoquic [lossy] socket PASS own_socket_api=yes server_sees_client_address_natively=1 probe_sent_from_quic_port=1 stun_style_packets_received_on_quic_port=196/200 quic_connection_healthy=1
    FIT picoquic [reorder] datagram PASS max_datagram_bytes=1100 sent=12000 received=12000 lost=0 library_reported_lost=3599 applied_latest=10403 stale_after_newer_dropped=1597 oversize_refused=1
