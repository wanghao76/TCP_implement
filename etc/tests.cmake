enable_testing ()

# WrappingIntegers 测试
add_test(NAME t_wrapping_ints_cmp         COMMAND wrapping_integers_cmp)
add_test(NAME t_wrapping_ints_unwrap      COMMAND wrapping_integers_unwrap)
add_test(NAME t_wrapping_ints_wrap        COMMAND wrapping_integers_wrap)
add_test(NAME t_wrapping_ints_roundtrip   COMMAND wrapping_integers_roundtrip)

# TCPReceiver 测试
add_test(NAME t_recv_connect         COMMAND recv_connect)
add_test(NAME t_recv_transmit        COMMAND recv_transmit)
add_test(NAME t_recv_window          COMMAND recv_window)
add_test(NAME t_recv_reorder         COMMAND recv_reorder)
add_test(NAME t_recv_close           COMMAND recv_close)
add_test(NAME t_recv_special         COMMAND recv_special)

# TCPSender 测试
add_test(NAME t_send_connect         COMMAND send_connect)
add_test(NAME t_send_transmit        COMMAND send_transmit)
add_test(NAME t_send_retx            COMMAND send_retx)
add_test(NAME t_send_window          COMMAND send_window)
add_test(NAME t_send_ack             COMMAND send_ack)
add_test(NAME t_send_close           COMMAND send_close)
add_test(NAME t_send_extra           COMMAND send_extra)

# StreamReassembler 测试
add_test(NAME t_strm_reassem_single      COMMAND fsm_stream_reassembler_single)
add_test(NAME t_strm_reassem_seq         COMMAND fsm_stream_reassembler_seq)
add_test(NAME t_strm_reassem_dup         COMMAND fsm_stream_reassembler_dup)
add_test(NAME t_strm_reassem_holes       COMMAND fsm_stream_reassembler_holes)
add_test(NAME t_strm_reassem_many        COMMAND fsm_stream_reassembler_many)
add_test(NAME t_strm_reassem_overlapping COMMAND fsm_stream_reassembler_overlapping)
add_test(NAME t_strm_reassem_win         COMMAND fsm_stream_reassembler_win)
add_test(NAME t_strm_reassem_cap         COMMAND fsm_stream_reassembler_cap)

# ByteStream 测试
add_test(NAME t_byte_stream_construction COMMAND byte_stream_construction)
add_test(NAME t_byte_stream_one_write    COMMAND byte_stream_one_write)
add_test(NAME t_byte_stream_two_writes   COMMAND byte_stream_two_writes)
add_test(NAME t_byte_stream_capacity     COMMAND byte_stream_capacity)
add_test(NAME t_byte_stream_many_writes  COMMAND byte_stream_many_writes)

# TCP/IP 解析器测试
add_test(NAME t_tcp_parser           COMMAND tcp_parser "${PROJECT_SOURCE_DIR}/tests/ipv4_parser.data")
add_test(NAME t_ipv4_parser          COMMAND ipv4_parser "${PROJECT_SOURCE_DIR}/tests/ipv4_parser.data")

# TCPConnection FSM 测试
add_test(NAME t_active_close         COMMAND fsm_active_close)
add_test(NAME t_passive_close        COMMAND fsm_passive_close)
add_test(NAME t_ack_rst              COMMAND fsm_ack_rst_relaxed)
add_test(NAME t_ack_rst_win          COMMAND fsm_ack_rst_win_relaxed)
add_test(NAME t_connect              COMMAND fsm_connect_relaxed)
add_test(NAME t_listen               COMMAND fsm_listen_relaxed)
add_test(NAME t_winsize              COMMAND fsm_winsize)
add_test(NAME t_retx                 COMMAND fsm_retx_relaxed)
add_test(NAME t_retx_win             COMMAND fsm_retx_win)
add_test(NAME t_loopback             COMMAND fsm_loopback)
add_test(NAME t_loopback_win         COMMAND fsm_loopback_win)
add_test(NAME t_reorder              COMMAND fsm_reorder)

# 便捷测试目标
add_custom_target (check COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure --timeout 10 -R "^t_"
                         COMMENT "Testing all...")
