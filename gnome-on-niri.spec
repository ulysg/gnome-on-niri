Name:           gnome-on-niri
Version:        0.1.0
Release:        2%{?dist}
Summary:        Present the GNOME Shell top bar as a layer-shell surface on Niri
License:        GPL-2.0-or-later
URL:            https://github.com/ulysg/gnome-on-niri
Source0:        %{url}/archive/refs/tags/v%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  meson >= 1.3.0
BuildRequires:  ninja-build
BuildRequires:  pkgconf-pkg-config
BuildRequires:  systemd-rpm-macros
BuildRequires:  pkgconfig(glib-2.0)
BuildRequires:  pkgconfig(gio-2.0)
BuildRequires:  pkgconfig(gobject-introspection-1.0)
BuildRequires:  pkgconfig(girepository-2.0)
BuildRequires:  pkgconfig(mutter-clutter-51)
BuildRequires:  pkgconfig(mutter-cogl-51)
BuildRequires:  pkgconfig(mutter-mtk-51)
BuildRequires:  pkgconfig(wayland-client)
BuildRequires:  pkgconfig(wayland-protocols)
BuildRequires:  pkgconfig(xkbcommon)
BuildRequires:  /usr/bin/wayland-scanner

Requires:       bash
Requires:       gnome-shell%{?_isa} >= 51
Requires:       gnome-shell%{?_isa} < 52
Requires:       mutter%{?_isa} >= 51
Requires:       mutter%{?_isa} < 52
Requires:       niri
Requires:       python3
Requires:       systemd
Requires:       xdg-dbus-proxy

%description
Presents the original GNOME Shell top bar as a Wayland layer-shell surface on
Niri. It runs a headless GNOME Shell 51 session with a native in-process
presenter and a small GNOME Shell extension.

%prep
%autosetup -n %{name}-%{version}

%build
%set_build_flags
meson setup build/native native \
    --prefix=%{_prefix} \
    --libdir=%{_libdir} \
    --buildtype=plain
meson compile -C build/native

%install
install -Dpm0755 bin/gnome-on-niri \
    %{buildroot}%{_bindir}/gnome-on-niri
install -Dpm0644 extension/niri-panel@local/metadata.json \
    %{buildroot}%{_datadir}/gnome-shell/extensions/niri-panel@local/metadata.json
install -Dpm0644 extension/niri-panel@local/extension.js \
    %{buildroot}%{_datadir}/gnome-shell/extensions/niri-panel@local/extension.js
install -Dpm0644 share/gnome-shell/modes/niri-panel.json \
    %{buildroot}%{_datadir}/gnome-shell/modes/niri-panel.json
install -Dpm0644 share/systemd/user/gnome-on-niri.service \
    %{buildroot}%{_userunitdir}/gnome-on-niri.service
install -Dpm0755 build/native/libniri-panel.so \
    %{buildroot}%{_libdir}/gnome-on-niri/libniri-panel.so
install -Dpm0755 build/native/libniri-panel-dbus.so \
    %{buildroot}%{_libdir}/gnome-on-niri/libniri-panel-dbus.so
install -Dpm0644 build/native/Niri-1.0.typelib \
    %{buildroot}%{_libdir}/gnome-on-niri/Niri-1.0.typelib

%check
bash -n bin/gnome-on-niri

%post
%systemd_user_post gnome-on-niri.service

%preun
%systemd_user_preun gnome-on-niri.service

%files
%doc README.md
%{_bindir}/gnome-on-niri
%{_datadir}/gnome-shell/extensions/niri-panel@local
%{_datadir}/gnome-shell/modes/niri-panel.json
%{_userunitdir}/gnome-on-niri.service
%{_libdir}/gnome-on-niri

%changelog
* Thu Dec 31 2026 ulysg <compte@ulys.ch> - 0.1.0-2
- Rebuild with overview dash, Niri screenshot integration, and 60 Hz capture
* Thu Dec 31 2026 ulysg <compte@ulys.ch> - 0.1.0-1
- Initial package
