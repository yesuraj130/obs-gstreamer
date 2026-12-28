#
# obs-gstreamer. OBS Studio plugin.
# Copyright (C) 2018-2021 Florian Zwoch <fzwoch@gmail.com>
#
# This file is part of obs-gstreamer.
#
# obs-gstreamer is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 2 of the License, or
# (at your option) any later version.
#
# obs-gstreamer is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with obs-gstreamer. If not, see <http://www.gnu.org/licenses/>.
#

project('obs-gstreamer', ['c', 'cpp'],
  default_options : [
    'prefix=~/.config/obs-studio/plugins/obs-gstreamer/bin/64bit',
    'libdir=',
    'cpp_std=c++17',
    'werror=false'
  ],
)

obs_dep = dependency('libobs', required : false)
if not obs_dep.found()
  obs_dep = meson.get_compiler('c').find_library('obs', has_headers : 'obs/obs.h', required : false)
endif
if not obs_dep.found()
  obs_dep = meson.get_compiler('c').find_library('obs', has_headers : 'obs.h')
endif

obs_frontend_dep = dependency('obs-frontend-api', required : false)
if not obs_frontend_dep.found()
  obs_frontend_dep = meson.get_compiler('cpp').find_library('obs-frontend-api', has_headers : 'obs/obs-frontend-api.h', required : false)
endif
if not obs_frontend_dep.found()
  obs_frontend_dep = meson.get_compiler('cpp').find_library('obs-frontend-api', has_headers : 'obs-frontend-api.h', required : false)
endif

name_suffix = []
if host_machine.system() == 'darwin'
  name_suffix = 'so'
endif

dock_opt = get_option('dock')
qt_dep = dependency('', required : false)
if not dock_opt.disabled()
  qt6 = import('qt6', required : false)
  qt_dep = dependency('qt6', version : '>= 6.4.0', modules : ['Core', 'Gui', 'Widgets'], required : false)
  if not qt_dep.found()
    qt_dep = dependency('Qt6Widgets', required : false)
  endif
  if not qt_dep.found()
    cpp = meson.get_compiler('cpp')
    qt_core = cpp.find_library('Qt6Core', required : false)
    qt_gui = cpp.find_library('Qt6Gui', required : false)
    qt_widgets = cpp.find_library('Qt6Widgets', required : false)
    if qt_core.found() and qt_gui.found() and qt_widgets.found()
      qt_dep = declare_dependency(dependencies : [qt_core, qt_gui, qt_widgets])
    endif
  endif
  if dock_opt.enabled() and not qt_dep.found()
    error('Qt6 (Core, Gui, Widgets) was requested (-Ddock=enabled) but not found.')
  endif
endif

webrtc_opt = get_option('webrtc')
webrtc_deps = []
enable_webrtc = false

if not webrtc_opt.disabled()
  gst_webrtc_dep = dependency('gstreamer-webrtc-1.0', required : webrtc_opt)
  gst_sdp_dep = dependency('gstreamer-sdp-1.0', required : webrtc_opt)
  libsoup_dep = dependency('libsoup-3.0', required : webrtc_opt)

  if gst_webrtc_dep.found() and gst_sdp_dep.found() and libsoup_dep.found()
    enable_webrtc = true
    webrtc_deps = [gst_webrtc_dep, gst_sdp_dep, libsoup_dep]
  endif
endif

extra_c_args = []
if enable_webrtc
  extra_c_args += ['-DENABLE_WEBRTC=1']
else
  extra_c_args += ['-DENABLE_WEBRTC=0']
endif

python_prog = find_program('python3', 'python')

version_c = custom_target(
  'version.c',
  output : 'version.c',
  command : [python_prog, files('generate-version.py'), '@OUTPUT@'],
  build_by_default : true,
  build_always_stale : true,
)

sources = [
  'gstreamer-helper.c',
  'gstreamer.c',
  'gstreamer-source.c',
  'gstreamer-encoder.c',
  'gstreamer-render-callback.c',
  'gstreamer-encoder-callback.c',
  'gstreamer-output-callback.c',
  'gstreamer-filter-callback.c',
  'gstreamer-master-pipeline.c',
  'gstreamer-rtspserver.c',
  'gstreamer-filter.c',
  'gstreamer-output.c',
  'gstreamer-webrtc.c',
  'gstreamer-rtsp-whep.c',
  version_c,
]

deps = [
  obs_dep,
  dependency('gstreamer-1.0', version : '>=1.28.0'),
  dependency('gstreamer-video-1.0'),
  dependency('gstreamer-audio-1.0'),
  dependency('gstreamer-app-1.0'),
  dependency('gstreamer-net-1.0'),
  dependency('gstreamer-rtsp-server-1.0'),
]

gst_d3d11_dep = dependency('gstreamer-d3d11-1.0', required : false)
if host_machine.system() == 'windows' and gst_d3d11_dep.found()
  deps += [gst_d3d11_dep]
  dxguid_dep = meson.get_compiler('c').find_library('dxguid', required : false)
  if dxguid_dep.found()
    deps += [dxguid_dep]
  endif
  extra_c_args += ['-DHAVE_GST_D3D11=1', '-DCOBJMACROS', '-DGST_USE_UNSTABLE_API']
else
  extra_c_args += ['-DHAVE_GST_D3D11=0']
endif

gst_gl_dep = dependency('gstreamer-gl-1.0', required : false)
if gst_gl_dep.found()
  deps += [gst_gl_dep]
  extra_c_args += ['-DHAVE_GST_GL=1', '-DGST_USE_UNSTABLE_API']
  gst_gl_egl_dep = dependency('gstreamer-gl-egl-1.0', required : false)
  if gst_gl_egl_dep.found()
    deps += [gst_gl_egl_dep]
    extra_c_args += ['-DHAVE_GST_GL_EGL=1']
  else
    extra_c_args += ['-DHAVE_GST_GL_EGL=0']
  endif
  gst_gl_x11_dep = dependency('gstreamer-gl-x11-1.0', required : false)
  if gst_gl_x11_dep.found()
    deps += [gst_gl_x11_dep]
    extra_c_args += ['-DHAVE_GST_GL_X11=1']
  else
    extra_c_args += ['-DHAVE_GST_GL_X11=0']
  endif
else
  extra_c_args += ['-DHAVE_GST_GL=0', '-DHAVE_GST_GL_EGL=0', '-DHAVE_GST_GL_X11=0']
endif

if not dock_opt.disabled() and qt_dep.found() and obs_frontend_dep.found()
  sources += ['gstreamer-master-pipeline-dock.cpp']
  deps += [qt_dep, obs_frontend_dep]
  extra_c_args += ['-DENABLE_DOCK=1']
else
  if dock_opt.enabled()
    error('Qt dock UI requested (-Ddock=enabled) but Qt (Core/Gui/Widgets) or obs-frontend-api was not found.')
  endif
  extra_c_args += ['-DENABLE_DOCK=0']
endif

deps += webrtc_deps

cc = meson.get_compiler('c')
obs_inc = []
if not cc.has_header('obs-module.h', dependencies : obs_dep)
  foreach dir : ['/usr/include/obs', '/usr/local/include/obs']
    if cc.has_header('obs-module.h', args : ['-I' + dir])
      obs_inc += include_directories(dir)
      extra_c_args += ['-I' + dir]
      break
    endif
  endforeach
endif

if cc.get_id() != 'msvc' and cc.get_id() != 'clang-cl'
  extra_c_args += ['-Wno-error']
else
  extra_c_args += ['/WX-']
endif

extra_cpp_args = extra_c_args
cpp_comp = meson.get_compiler('cpp')
if cpp_comp.get_id() != 'msvc' and cpp_comp.get_id() != 'clang-cl'
  extra_cpp_args += ['-Wno-error']
else
  extra_cpp_args += ['/WX-']
endif

shlib_kwargs = {}
if host_machine.system() == 'darwin'
  shlib_kwargs += {'name_suffix': 'so'}
endif

shared_library('obs-gstreamer',
  sources,
  name_prefix : '',
  c_args : extra_c_args,
  cpp_args : extra_cpp_args,
  include_directories : obs_inc,
  dependencies : deps,
  install : true,
  kwargs : shlib_kwargs,
)
