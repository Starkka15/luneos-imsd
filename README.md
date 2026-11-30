# luneos-imsd

IMS client for LuneOS phones whose modem does no IMS itself (for example
the Samsung Galaxy A3 2015). It rides on the VoWiFi ePDG tunnel that
`luneos-vowifi` brings up with strongSwan, and does the IMS side on the
host:

- IMS-AKA on the USIM through oFono (`SimAuthentication.UmtsAuthenticate`),
  including the AUTS resynchronisation (RFC 3310)
- sec-agree (RFC 3329, TS 33.203): the four IPsec transport SAs to the
  P-CSCF, installed over netlink XFRM and nested in the ePDG tunnel
- registration, refresh before expiry, de-registration on stop
  (TS 24.229 5.1.1), with a back-off and a stop after two rejections so a
  misconfiguration cannot get the SIM barred

The registration is published on the system bus:

    org.webosports.Ims  /org/webosports/Ims
    org.webosports.Ims.Registration: State, AssociatedUris, Pcscf

The tunnel is described by `/run/luneos-vowifi/ims.env`, written by the
`luneos-vowifi` updown hook (inner address, P-CSCFs, ePDG, tunnel reqid).

## Building

    meson setup build && ninja -C build && meson test -C build

Needs GLib 2.66+ and libosip2.

## Status

Registration works on Vodafone NL over Wi-Fi. Voice calls (INVITE,
AMR-WB/AMR media) and an oFono plugin for the phone app are in progress;
until then the REGISTER does not advertise voice or SMS, so the network
keeps those on the circuit-switched side.

## License

Apache-2.0
