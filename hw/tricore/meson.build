tricore_ss = ss.source_set()
tricore_ss.add(when: 'CONFIG_TRICORE_TESTBOARD', if_true: files('tricore_testboard.c'))
tricore_ss.add(when: 'CONFIG_TRICORE_TESTBOARD', if_true: files('tricore_testdevice.c'))
tricore_ss.add(when: 'CONFIG_TRIBOARD', if_true: files('triboard.c'))
tricore_ss.add(when: 'CONFIG_TC27X_SOC', if_true: files('tc27x_soc.c'))


tricore_ss.add(when: 'CONFIG_KIT_TC397_TFT', if_true: files('kit_tc397_tft.c'))
tricore_ss.add(when: 'CONFIG_TC39X_SOC', if_true: files('tc39xb_soc.c', 'tc397_testboard.c'))
tricore_ss.add(when: 'CONFIG_TRICORE_SCU', if_true: files('tricore_scu.c'))
tricore_ss.add(when: 'CONFIG_TRICORE_SFR', if_true: files('tricore_sfr.c'))
tricore_ss.add(when: 'CONFIG_TRICORE_VIRT', if_true: files('tricore_virt.c'))

hw_arch += {'tricore': tricore_ss}

specific_ss.add(when: 'CONFIG_TC4X_CLOCK', if_true: files('tc4x_clock.c'))
specific_ss.add(when: 'CONFIG_TC4X_CPU', if_true: files('tc4x_cpu.c', 'tc4x_stm.c'))

specific_ss.add(when: 'CONFIG_TC4DX_SOC', if_true: files(
  'tc4x_board.c', 'tc4dx_soc.c', 'tc4x_lmu.c', 'tc4x_hsphy.c', 'tc4x_adc.c', 'tc4x_nvmr.c',
  'tc4x_egtm.c', 'tc4x_i2c.c', 'tc4x_geth.c', 'tc4x_smm.c', 'tc4x_vmt.c',
  'tc4x_peripheral_time.c', 'tc4x_dma.c', 'tc4x_qspi.c', 'tc4x_sent.c', 'tc4x_can.c', 'tc4x_wtu.c',
  'tc4x_scu_trap.c', 'tc4x_smu.c', 'tc4x_port.c', 'tc4x_e52141.c',
  'tc4x_dre.c'))
