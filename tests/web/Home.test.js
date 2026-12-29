import { mount, flushPromises } from '@vue/test-utils'
import { afterEach, describe, expect, it, vi } from 'vitest'

vi.mock('../../src_assets/common/assets/web/Navbar.vue', () => ({
  default: { template: '<div />' },
}))
vi.mock('../../src_assets/common/assets/web/ResourceCard.vue', () => ({
  default: { template: '<div />' },
}))

import Home from '../../src_assets/common/assets/web/Home.vue'

async function mountHome(platform, {
  controller,
  notifyPreReleases,
  developmentVersion = true,
  licensed = true,
  serviceAvailable = true,
  gamepadDriver = 'virtualhid',
  permissions = [],
  openVhf = false,
  broker = true,
  previews = [],
  offline = false,
} = {}) {
  vi.stubGlobal('fetch', vi.fn(async url => {
    if (url === './api/config') {
      return { json: async () => ({ platform, controller, notify_pre_releases: notifyPreReleases, gamepad_driver: gamepadDriver, version: '2026.927.1200' }) }
    }
    if (url === './api/virtual-input/status') {
      return {
        json: async () => ({
          open_vhf_available: openVhf,
          virtualhid: { installed: broker, development_version: developmentVersion, version_compatible: true },
          vigembus: { installed: false, version_compatible: false },
        }),
      }
    }
    if (url === './api/permissions') {
      return { json: async () => ({ permissions }) }
    }
    if (url === './api/virtual-input/license') {
      return { json: async () => ({ licensed, service_available: serviceAvailable }) }
    }
    if (url === './api/logs') {
      return { text: async () => '' }
    }
    if (url === 'https://api.github.com/repos/kirito12136/Sunshine/releases/latest') {
      if (offline) throw new Error('offline')
      return { json: async () => ({ tag_name: 'v0.0.5' }) }
    }
    if (url === 'https://api.github.com/repos/kirito12136/Sunshine/releases') {
      return { json: async () => previews }
    }
    throw new Error(`Unexpected fetch: ${url}`)
  }))

  const wrapper = mount(Home, {
    global: {
      mocks: { $t: key => key },
      stubs: { RouterLink: true },
    },
  })
  await flushPromises()
  return wrapper
}

afterEach(() => {
  vi.unstubAllGlobals()
})

describe('development broker home notice', () => {
  it('links to permission controls when macOS is missing required access', async () => {
    const wrapper = await mountHome('macos', { permissions: [
      { id: 'screen_recording', status: 'denied', required: true, verifiable: true },
      { id: 'notifications', status: 'denied', required: false, verifiable: true },
      { id: 'local_network', status: 'on_use', required: true, verifiable: false },
    ] })
    expect(wrapper.text()).toContain('index.permissions_missing_title')
    expect(wrapper.findAll('.alert-warning a, .alert-warning router-link-stub').length).toBeGreaterThan(0)
    wrapper.unmount()
  })

  it('links to permission guidance when Windows cannot access its config directory', async () => {
    const wrapper = await mountHome('windows', { permissions: [
      { id: 'config_directory', status: 'denied', required: true, verifiable: true },
    ] })
    expect(wrapper.text()).toContain('index.permissions_missing_title')
    wrapper.unmount()
  })

  it.each([['disabled', false], ['enabled', true]])('interprets %s pre-release notifications', async (setting, expected) => {
    const wrapper = await mountHome('windows', { notifyPreReleases: setting })
    expect(wrapper.vm.notifyPreReleases).toBe(expected)
    wrapper.unmount()
  })

  it.each(['windows', 'macos'])('shows the development card on %s', async platform => {
    const wrapper = await mountHome(platform)

    expect(fetch).toHaveBeenCalledWith('./api/virtual-input/status')
    expect(wrapper.get('.alert.my-4').text()).toContain('index.virtualhid_development_title')
    expect(wrapper.get('.alert.my-4').text()).toContain('index.virtualhid_development_desc')
    wrapper.unmount()
  })

  it('prioritizes a macOS license warning over the development card', async () => {
    const wrapper = await mountHome('macos', { licensed: false })

    expect(wrapper.get('.alert.my-4').text()).toContain('index.virtualhid_macos_license_title')
    expect(wrapper.get('.alert.my-4').text()).not.toContain('index.virtualhid_development_title')
    wrapper.unmount()
  })

  it('shows the macOS broker warning when the license service is unavailable', async () => {
    const wrapper = await mountHome('macos', { licensed: false, serviceAvailable: false })

    expect(wrapper.get('.alert.my-4').text()).toContain('index.virtualhid_broker_unavailable_title')
    expect(wrapper.get('.alert.my-4').text()).not.toContain('index.virtualhid_development_title')
    wrapper.unmount()
  })

  it('does not show a development card for a stable macOS broker', async () => {
    const wrapper = await mountHome('macos', { developmentVersion: false })

    expect(wrapper.find('.alert.my-4').exists()).toBe(false)
    wrapper.unmount()
  })

  it.each(['disabled', 'disable', 'false', 'no', 'OFF', '0', false, 0])('skips broker checks with controller set to %j', async controller => {
    const wrapper = await mountHome('windows', { controller, licensed: false })

    expect(wrapper.find('.alert.my-4').exists()).toBe(false)
    expect(fetch).not.toHaveBeenCalledWith('./api/virtual-input/status')
    expect(fetch).not.toHaveBeenCalledWith('./api/virtual-input/license')
    expect(fetch).toHaveBeenCalledWith('./api/logs')
    wrapper.unmount()
  })

  it.each([undefined, 'enabled', 'yes', '1'])('shows the Windows license warning with controller set to %s', async controller => {
    const wrapper = await mountHome('windows', { controller, licensed: false })

    expect(wrapper.get('.alert.my-4').text()).toContain('index.virtualhid_license_invalid_desc')
    wrapper.unmount()
  })

  it.each([false, true])('keeps working Open VHF in ALL mode without a broker (offline=%s)', async offline => {
    const wrapper = await mountHome('windows', { gamepadDriver: 'all', openVhf: true, broker: false, offline, notifyPreReleases: 'enabled' })
    expect(fetch).toHaveBeenCalledWith('https://api.github.com/repos/kirito12136/Sunshine/releases/latest')
    expect(fetch).toHaveBeenCalledWith('./api/virtual-input/status')
    expect(wrapper.vm.preReleaseVersion).toBeNull()
    expect(wrapper.vm.virtualInputNotice).toBeNull()
    wrapper.unmount()
  })

  it('retains a missing driver warning when ALL has no usable backend', async () => {
    const wrapper = await mountHome('windows', { gamepadDriver: 'all', broker: false })
    expect(wrapper.text()).toContain('index.virtual_input_unavailable_title')
    wrapper.unmount()
  })

  it.each([['macos', 'none'], ['windows', 'open_vhf']])('skips broker checks on %s with driver %s', async (platform, gamepadDriver) => {
    const wrapper = await mountHome(platform, { gamepadDriver, licensed: false })

    expect(fetch).not.toHaveBeenCalledWith('./api/virtual-input/status')
    expect(fetch).not.toHaveBeenCalledWith('./api/virtual-input/license')
    expect(wrapper.find('.alert.my-4').exists()).toBe(false)
    wrapper.unmount()
  })
})
