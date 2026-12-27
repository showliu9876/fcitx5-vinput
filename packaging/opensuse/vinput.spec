%global debug_package %{nil}
%bcond_without local_asr

%if %{with local_asr}
%global sherpa_onnx_ver @SHERPA_ONNX_VERSION@
%global __provides_exclude_from ^%{_libdir}/vinput/.*$
%global __requires_exclude_from ^%{_libdir}/vinput/.*$
%global __requires_exclude ^lib(onnxruntime|sherpa-onnx-c-api|sherpa-onnx-cxx-api)\.so(\(.*\))?$

Name:           fcitx5-vinput
Source1:        sherpa-onnx-v%{sherpa_onnx_ver}-linux-x64-shared-no-tts.tar.bz2
%else
Name:           fcitx5-vinput-lite
%endif

Version:        @VINPUT_VERSION@
Release:        1
Summary:        Voice input for Fcitx5 with local/cloud ASR and LLM post-processing
License:        GPL-3.0-only
URL:            https://github.com/vinput-universe/vinput
Source0:        %{url}/archive/v%{version}/vinput-%{version}.tar.gz

%if ! %{with local_asr}
Provides:       fcitx5-vinput = %{version}-%{release}
Conflicts:      fcitx5-vinput
%else
Conflicts:      fcitx5-vinput-lite
%endif
Conflicts:      ibus-vinput
Conflicts:      ibus-vinput-lite
Conflicts:      fcitx4-vinput
Conflicts:      fcitx4-vinput-lite

BuildRequires:  cmake >= 3.23
BuildRequires:  ninja
BuildRequires:  clang17
BuildRequires:  mold
BuildRequires:  gettext-tools
BuildRequires:  pkg-config
BuildRequires:  systemd-rpm-macros
BuildRequires:  fcitx5-devel
BuildRequires:  ibus-devel
BuildRequires:  qt6-base-devel
BuildRequires:  qt6-tools-devel
BuildRequires:  libcurl-devel
BuildRequires:  libarchive-devel
BuildRequires:  libopenblas_pthreads-devel
BuildRequires:  libpulse-devel
BuildRequires:  systemd-devel
BuildRequires:  libxkbcommon-devel
BuildRequires:  lapack-devel
BuildRequires:  openblas-common-devel

Requires:       fcitx5 >= 5.0.5
Requires:       systemd
Recommends:     (pipewire-pulseaudio or pulseaudio)
Recommends:     libopus0

%description
Self-contained voice input package for Fcitx5 (daemon, CLI, GUI, and Fcitx5
addon) with local/cloud ASR and LLM post-processing via OpenAI-compatible APIs.

%if %{with local_asr}
%package -n ibus-vinput
Summary:        Voice input for IBus with local/cloud ASR and LLM post-processing
Requires:       ibus
Requires:       systemd
Recommends:     (pipewire-pulseaudio or pulseaudio)
Recommends:     libopus0
Conflicts:      ibus-vinput-lite
Conflicts:      fcitx5-vinput
Conflicts:      fcitx5-vinput-lite
Conflicts:      fcitx4-vinput
Conflicts:      fcitx4-vinput-lite

%description -n ibus-vinput
Self-contained voice input package for IBus (daemon, CLI, GUI, and IBus
engine) with local/cloud ASR and LLM post-processing via OpenAI-compatible APIs.
%else
%package -n ibus-vinput-lite
Summary:        Voice input for IBus (Lite build, without local ASR)
Requires:       ibus
Requires:       systemd
Recommends:     (pipewire-pulseaudio or pulseaudio)
Recommends:     libopus0
Provides:       ibus-vinput = %{version}-%{release}
Conflicts:      ibus-vinput
Conflicts:      fcitx5-vinput
Conflicts:      fcitx5-vinput-lite
Conflicts:      fcitx4-vinput
Conflicts:      fcitx4-vinput-lite

%description -n ibus-vinput-lite
Self-contained cloud voice input package for IBus (daemon, CLI, GUI, and IBus
engine) with cloud ASR and LLM post-processing, built without local ASR.
%endif

%prep
%autosetup -n vinput-%{version}

%build
export CC=clang-17
export CXX=clang++-17
%if %{with local_asr}
bash scripts/build-sherpa-onnx.sh %{sherpa_onnx_ver} %{_builddir}/sherpa-onnx-install %{SOURCE1}
cmake -S . -B build -G Ninja \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DCMAKE_INSTALL_LIBDIR=%{_libdir} \
    -DCMAKE_INSTALL_LIBEXECDIR=%{_libexecdir} \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH=%{_builddir}/sherpa-onnx-install \
    -DVINPUT_BUILD_CORE=ON \
    -DVINPUT_ENABLE_LOCAL_ASR=ON \
    -DVINPUT_BUILD_FCITX5_ADDON=ON \
    -DVINPUT_BUILD_FCITX4_ADDON=OFF \
    -DVINPUT_BUILD_IBUS_FRONTEND=ON \
    -DBUILD_TESTING=OFF \
    -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold \
    -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=mold \
    -DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=mold \
    -DVINPUT_PROJECT_VERSION=%{version} \
    -DVINPUT_PACKAGE_RELEASE=%{release} \
    -DVINPUT_PACKAGE_HOMEPAGE_URL=%{url}
%else
cmake -S . -B build -G Ninja \
    -DCMAKE_INSTALL_PREFIX=%{_prefix} \
    -DCMAKE_INSTALL_LIBDIR=%{_libdir} \
    -DCMAKE_INSTALL_LIBEXECDIR=%{_libexecdir} \
    -DCMAKE_BUILD_TYPE=Release \
    -DVINPUT_BUILD_CORE=ON \
    -DVINPUT_ENABLE_LOCAL_ASR=OFF \
    -DVINPUT_BUILD_FCITX5_ADDON=ON \
    -DVINPUT_BUILD_FCITX4_ADDON=OFF \
    -DVINPUT_BUILD_IBUS_FRONTEND=ON \
    -DBUILD_TESTING=OFF \
    -DCMAKE_EXE_LINKER_FLAGS=-fuse-ld=mold \
    -DCMAKE_SHARED_LINKER_FLAGS=-fuse-ld=mold \
    -DCMAKE_MODULE_LINKER_FLAGS=-fuse-ld=mold \
    -DVINPUT_PROJECT_VERSION=%{version} \
    -DVINPUT_PACKAGE_RELEASE=%{release} \
    -DVINPUT_PACKAGE_HOMEPAGE_URL=%{url}
%endif
cmake --build build

%install
DESTDIR=%{buildroot} cmake --install build --prefix %{_prefix} --verbose

%post
%systemd_user_post vinput-daemon.service

%preun
%systemd_user_preun vinput-daemon.service

%if %{with local_asr}
%post -n ibus-vinput
%systemd_user_post vinput-daemon.service

%preun -n ibus-vinput
%systemd_user_preun vinput-daemon.service
%else
%post -n ibus-vinput-lite
%systemd_user_post vinput-daemon.service

%preun -n ibus-vinput-lite
%systemd_user_preun vinput-daemon.service
%endif

%files
%license LICENSE
%{_bindir}/vinput
%{_bindir}/vinput-daemon
%{_bindir}/vinput-gui
%{_libdir}/fcitx5/fcitx5-vinput.so
%if %{with local_asr}
%{_libdir}/vinput/
%endif
%{_datadir}/fcitx5/addon/vinput.conf
%{_datadir}/dbus-1/services/org.vinput.Daemon.service
%{_datadir}/systemd/user/vinput-daemon.service
%{_datadir}/locale/*/LC_MESSAGES/vinput.mo
%{_datadir}/vinput/
%{_datadir}/applications/vinput-gui.desktop
%{_datadir}/icons/hicolor/
%{_mandir}/man*/*
%{_mandir}/*/man*/*
%{_datadir}/bash-completion/completions/vinput
%{_datadir}/zsh/site-functions/_vinput
%{_datadir}/fish/vendor_completions.d/vinput.fish
%{_prefix}/lib/udev/rules.d/70-vinput.rules

%if %{with local_asr}
%files -n ibus-vinput
%else
%files -n ibus-vinput-lite
%endif
%license LICENSE
%{_bindir}/vinput
%{_bindir}/vinput-daemon
%{_bindir}/vinput-gui
%{_libexecdir}/ibus-engine-vinput
%if %{with local_asr}
%{_libdir}/vinput/
%endif
%{_datadir}/ibus/component/vinput.xml
%{_datadir}/dbus-1/services/org.vinput.Daemon.service
%{_datadir}/systemd/user/vinput-daemon.service
%{_datadir}/locale/*/LC_MESSAGES/vinput.mo
%{_datadir}/vinput/
%{_datadir}/applications/vinput-gui.desktop
%{_datadir}/icons/hicolor/
%{_mandir}/man*/*
%{_mandir}/*/man*/*
%{_datadir}/bash-completion/completions/vinput
%{_datadir}/zsh/site-functions/_vinput
%{_datadir}/fish/vendor_completions.d/vinput.fish
%{_prefix}/lib/udev/rules.d/70-vinput.rules

%changelog
* Sun Dec 13 2026 xifan2333 <noreply@github.com> - @VINPUT_VERSION@-1
- Build self-contained fcitx5-vinput and ibus-vinput (+ -lite) packages for 3.0
