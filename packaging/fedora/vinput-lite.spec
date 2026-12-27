%global debug_package %{nil}

Name:           fcitx5-vinput-lite
Version:        @VINPUT_VERSION@
Release:        1%{?dist}
Summary:        Voice input for Fcitx5 (Lite build, without local ASR)
License:        GPL-3.0-only
URL:            https://github.com/vinput-universe/vinput
Source0:        %{url}/archive/v%{version}/vinput-%{version}.tar.gz

Provides:       fcitx5-vinput = %{version}-%{release}
Conflicts:      fcitx5-vinput
Conflicts:      ibus-vinput
Conflicts:      ibus-vinput-lite
Conflicts:      fcitx4-vinput
Conflicts:      fcitx4-vinput-lite

BuildRequires:  cmake >= 3.16
BuildRequires:  ninja-build
BuildRequires:  clang
BuildRequires:  mold
BuildRequires:  pkgconfig
BuildRequires:  gettext
BuildRequires:  systemd-rpm-macros
BuildRequires:  cmake(Fcitx5Core)
BuildRequires:  cmake(Fcitx5Config)
BuildRequires:  ibus-devel
BuildRequires:  cmake(Qt6Core)
BuildRequires:  cmake(Qt6Gui)
BuildRequires:  cmake(Qt6Widgets)
BuildRequires:  cmake(Qt6Network)
BuildRequires:  cmake(Qt6LinguistTools)
BuildRequires:  pkgconfig(libcurl)
BuildRequires:  pkgconfig(libarchive)
BuildRequires:  pkgconfig(libpulse)
BuildRequires:  pkgconfig(libsystemd)
BuildRequires:  pkgconfig(xkbcommon)

Requires:       fcitx5 >= 5.0.5
Requires:       systemd
Requires:       qt6-qtbase
Recommends:     pulseaudio-daemon
Recommends:     opus

%description
Self-contained cloud voice input package for Fcitx5 (daemon, CLI, GUI, and
Fcitx5 addon) with cloud ASR and LLM post-processing, built without local ASR.

%package -n ibus-vinput-lite
Summary:        Voice input for IBus (Lite build, without local ASR)
Requires:       ibus
Requires:       systemd
Requires:       qt6-qtbase
Recommends:     pulseaudio-daemon
Recommends:     opus
Provides:       ibus-vinput = %{version}-%{release}
Conflicts:      ibus-vinput
Conflicts:      fcitx5-vinput
Conflicts:      fcitx5-vinput-lite
Conflicts:      fcitx4-vinput
Conflicts:      fcitx4-vinput-lite

%description -n ibus-vinput-lite
Self-contained cloud voice input package for IBus (daemon, CLI, GUI, and IBus
engine) with cloud ASR and LLM post-processing, built without local ASR.

%prep
%autosetup -n vinput-%{version}

%build
export CC=clang
export CXX=clang++
%cmake -G Ninja \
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
%cmake_build

%install
%cmake_install

%post
%systemd_user_post vinput-daemon.service

%preun
%systemd_user_preun vinput-daemon.service

%post -n ibus-vinput-lite
%systemd_user_post vinput-daemon.service

%preun -n ibus-vinput-lite
%systemd_user_preun vinput-daemon.service

%files
%license LICENSE
%{_bindir}/vinput
%{_bindir}/vinput-daemon
%{_bindir}/vinput-gui
%{_libdir}/fcitx5/fcitx5-vinput.so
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

%files -n ibus-vinput-lite
%license LICENSE
%{_bindir}/vinput
%{_bindir}/vinput-daemon
%{_bindir}/vinput-gui
%{_libexecdir}/ibus-engine-vinput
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
* Sun Dec 13 2026 xifan2333 <noreply@github.com> - 3.0.0-1
- Build self-contained fcitx5-vinput-lite and ibus-vinput-lite packages for 3.0
