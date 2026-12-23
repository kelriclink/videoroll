#define _GNU_SOURCE
#include "videoroll/sau_config_policy.h"
#include <locale.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>

static bool ascii_digit(unsigned char c){return c>='0'&&c<='9';}
static bool ascii_alnum(unsigned char c){
    return ascii_digit(c)||(c>='A'&&c<='Z')||(c>='a'&&c<='z');
}
bool vr_sau_account_name(const char *raw,size_t length,char out[65]){
    if(!out)return false;
    out[0]=0;
    if(!raw||length>INT32_MAX)return false;
    int32_t left=0,right=(int32_t)length;
    while(left<right){
        int32_t next=left;UChar32 cp;
        U8_NEXT((const uint8_t*)raw,next,right,cp);
        if(cp<0)return false;
        if(!u_isUWhiteSpace(cp))break;
        left=next;
    }
    while(left<right){
        int32_t prev=right;UChar32 cp;
        U8_PREV((const uint8_t*)raw,left,prev,cp);
        if(cp<0)return false;
        if(!u_isUWhiteSpace(cp))break;
        right=prev;
    }
    size_t n=(size_t)(right-left);
    if(n==0||n>64||!ascii_alnum((unsigned char)raw[left]))return false;
    for(int32_t i=left;i<right;++i){
        unsigned char c=(unsigned char)raw[i];
        if(!ascii_alnum(c)&&c!='.'&&c!='_'&&c!='-')return false;
    }
    memcpy(out,raw+left,n);out[n]=0;return true;
}
/* Rust f64::from_str accepts decimal syntax and nonfinite special tokens,
 * not C hex floats, whitespace, or NaN payloads. Invalid syntax falls back
 * to the Rust default; successfully parsed nonfinite/out-of-range fails.
 */
static bool decimal_syntax(const char *s){
    if(*s=='+'||*s=='-')++s;
    if(!strcasecmp(s,"nan")||!strcasecmp(s,"inf")||!strcasecmp(s,"infinity"))return true;
    bool digits=false;
    while(ascii_digit((unsigned char)*s)){digits=true;++s;}
    if(*s=='.'){++s;while(ascii_digit((unsigned char)*s)){digits=true;++s;}}
    if(!digits)return false;
    if(*s=='e'||*s=='E'){
        ++s;if(*s=='+'||*s=='-')++s;
        if(!ascii_digit((unsigned char)*s))return false;
        while(ascii_digit((unsigned char)*s))++s;
    }
    return *s==0;
}
static bool no_controls(const char *s){
    size_t len=strlen(s);
    if(len>INT32_MAX)return false;
    for(int32_t i=0;i<(int32_t)len;){
        UChar32 cp;U8_NEXT((const uint8_t*)s,i,(int32_t)len,cp);
        if(cp<0||u_charType(cp)==U_CONTROL_CHAR)return false;
    }
    return true;
}
vr_sau_config_result vr_sau_login_config_validate(const char *timeout,const char *display,
    const char *browser_url,vr_sau_login_config *out){
    if(!out)return VR_SAU_CONFIG_BAD_DISPLAY_URL;
    *out=(vr_sau_login_config){0};
    double secs=900.0;
    if(timeout&&decimal_syntax(timeout)){
        locale_t locale=newlocale(LC_NUMERIC_MASK,"C",(locale_t)0);
        if(!locale)return VR_SAU_CONFIG_BAD_TIMEOUT;
        char *end=NULL;secs=strtod_l(timeout,&end,locale);freelocale(locale);
        if(!end||*end)secs=900.0;
    }
    if(!isfinite(secs)||secs<1.0||secs>3600.0)return VR_SAU_CONFIG_BAD_TIMEOUT;
    if(!display)display=":99";
    if(!browser_url)browser_url="/social-login/vnc.html?autoconnect=1&resize=scale&path=/social-login/websockify";
    if(!*display||!no_controls(display)||strncmp(browser_url,"/social-login/",14U)||
       strchr(browser_url,'\\')||!no_controls(browser_url))return VR_SAU_CONFIG_BAD_DISPLAY_URL;
    *out=(vr_sau_login_config){secs,display,browser_url};return VR_SAU_CONFIG_OK;
}
